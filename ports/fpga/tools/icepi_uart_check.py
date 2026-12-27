#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Judge the Icepi Zero SHA-256 test from its UART lines.

bitgpt_sha256_icepi_top sends, once per run:

    <64 hex digits> <P|F> <flags hex digit> CR LF

This listener opens the FT231X port read-only (nothing is ever written to the
board), collects lines until --lines good ones arrive or --timeout expires, and
passes only when each good line carries the expected digest, verdict and flags.
By default that is image_identity.json's image_sha256 with verdict P and flags
0.  With --expect <fault.json> from image_fault_hex.py it is the corrupted
image's digest with verdict F and the flag the comparator must raise, so the
same listener judges the fault-injected bitstreams.  Standard library only.
"""
import argparse
import json
import os
import re
import select
import sys
import termios
import time

LINE_RE = re.compile(rb"^([0-9a-f]{64}) ([PF]) ([0-9a-f])$")


def open_port(path, baud):
    speed = getattr(termios, f"B{baud}")
    fd = os.open(path, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0                                             # iflag: raw
    attrs[1] = 0                                             # oflag
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL  # 8N1, no flow control
    attrs[3] = 0                                             # lflag: raw
    attrs[4] = speed
    attrs[5] = speed
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIFLUSH)
    return fd


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True,
                    help="the serial port; macOS /dev/cu.usbserial-*, Linux /dev/ttyUSB*")
    ap.add_argument("--identity", default="ports/fpga/image_identity.json")
    ap.add_argument("--expect", default=None,
                    help="fault.json from image_fault_hex.py; expect its digest, F and flags")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--lines", type=int, default=3, help="good lines required")
    ap.add_argument("--timeout", type=float, default=10.0)
    ap.add_argument("--wait-port", type=float, default=15.0,
                    help="seconds to wait for the device node to appear")
    args = ap.parse_args()

    if args.expect:
        fault = json.load(open(args.expect))
        expected = (fault["image_sha256"].encode(), fault["expected_verdict"].encode(),
                    fault["expected_flags"].encode())
    else:
        expected = (json.load(open(args.identity))["image_sha256"].encode(), b"P", b"0")
    expect_tag = (expected[1] + expected[2]).decode()
    deadline = time.monotonic() + args.wait_port
    while not os.path.exists(args.port):
        if time.monotonic() > deadline:
            print(f"ICEPI_UART=FAIL no such port {args.port}")
            return 1
        time.sleep(0.2)
    fd = open_port(args.port, args.baud)
    t0 = time.monotonic()
    buf = b""
    raw_total = 0
    good = 0
    bad = 0
    stamps = []
    try:
        while time.monotonic() - t0 < args.timeout and good < args.lines:
            r, _, _ = select.select([fd], [], [], 0.25)
            if not r:
                continue
            chunk = os.read(fd, 4096)
            if not chunk:
                continue
            raw_total += len(chunk)
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.rstrip(b"\r")
                m = LINE_RE.match(line)
                now = time.monotonic() - t0
                if not m:
                    if line:
                        print(f"  {now:6.2f}s junk {line[:80]!r}")
                    continue
                digest, verdict, flags = m.groups()
                ok = (digest, verdict, flags) == expected
                good += ok
                bad += not ok
                stamps.append(now)
                tag = "ok " if ok else "BAD"
                print(f"  {now:6.2f}s {tag} {line.decode()}"
                      + ("" if ok else f"  (expected {b' '.join(expected).decode()})"))
    finally:
        os.close(fd)
    period = ""
    if len(stamps) >= 2:
        gaps = [b - a for a, b in zip(stamps, stamps[1:])]
        period = f" period={sum(gaps) / len(gaps):.2f}s"
    status = "PASS" if good >= args.lines and bad == 0 else "FAIL"
    print(f"ICEPI_UART={status} good={good} bad={bad} bytes={raw_total} "
          f"expect={expect_tag} port={args.port} baud={args.baud}{period}")
    return 0 if status == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
