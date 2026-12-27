#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Host side of the Icepi Zero MODEL_END test (bitgpt_model_end_icepi_top).

For each case the tool writes the MODEL_BEGIN payload of PROTOCOL.md section 7
to the FT231X port as 36 raw bytes, the image length (4, big endian) then a
SHA-256 (32), and reads the device's reply line:

    <64 hex digits> <P|F> <flags hex digit> CR LF

The pristine cases: the pinned declaration must pass; a wrong digest must fail
check 4 (flag 1); a length above the ROM's must fail check 1 (flag 8), one
below it check 2 (flag 4).  With --expect <fault.json> from image_fault_hex.py
the ROM holds a corrupted image: the pinned declaration must fail with the
flag recorded there and the recomputed one with check 5 (flag 4), or check 3
(flag 2) when the fault hits the fingerprint.  This tool writes to the board's
UART, so it runs only with the maintainer's approval.  Standard library only.
"""
import argparse
import hashlib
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
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = 0
    attrs[1] = 0
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[3] = 0
    attrs[4] = speed
    attrs[5] = speed
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    termios.tcflush(fd, termios.TCIOFLUSH)
    return fd


def read_line(fd, timeout):
    buf = b""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        ready, _, _ = select.select([fd], [], [], 0.05)
        if not ready:
            continue
        chunk = os.read(fd, 256)
        if not chunk:
            continue
        buf += chunk
        if b"\n" in buf:
            line, _, _ = buf.partition(b"\n")
            return line.rstrip(b"\r")
    return None


def run_case(fd, name, declared, digest, expect, timeout):
    termios.tcflush(fd, termios.TCIFLUSH)
    payload = declared.to_bytes(4, "big") + digest
    assert len(payload) == 36
    os.write(fd, payload)
    line = read_line(fd, timeout)
    got = line.decode("ascii", "replace") if line is not None else "<timeout>"
    ok = line is not None and LINE_RE.match(line) is not None and got == expect
    print(f"{name:<24} {'PASS' if ok else 'FAIL'} got=\"{got}\" expect=\"{expect}\"")
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True,
                    help="the serial port; macOS /dev/cu.usbserial-*, Linux /dev/ttyUSB*")
    ap.add_argument("--image", default="build/development/fpga/model_image.bin")
    ap.add_argument("--identity", default="ports/fpga/image_identity.json")
    ap.add_argument("--expect", default=None,
                    help="fault.json from image_fault_hex.py: the ROM holds that corrupted image")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--timeout", type=float, default=2.0, help="seconds to wait for each reply")
    ap.add_argument("--wait-port", type=float, default=15.0)
    args = ap.parse_args()

    with open(args.identity) as fh:
        identity = json.load(fh)
    with open(args.image, "rb") as fh:
        img = fh.read()
    pinned = hashlib.sha256(img).hexdigest()
    if len(img) != identity["image_bytes"] or pinned != identity["image_sha256"]:
        print(f"MODEL_END_HOST=FAIL image {args.image} is not the pinned image")
        return 2
    n = len(img)

    deadline = time.monotonic() + args.wait_port
    while not os.path.exists(args.port) and time.monotonic() < deadline:
        time.sleep(0.2)
    fd = open_port(args.port, args.baud)
    time.sleep(0.2)

    cases = []
    if args.expect:
        with open(args.expect) as fh:
            fault = json.load(fh)
        rom_digest = fault["image_sha256"]
        flags = int(fault["expected_flags"]) if "expected_flags" in fault else int(fault["flags"])
        fp_hit = flags == 2
        cases.append(("fault-host-pinned", n, bytes.fromhex(pinned), f"{rom_digest} F {2 if fp_hit else 1:x}"))
        cases.append(("fault-host-recomputed", n, bytes.fromhex(rom_digest), f"{rom_digest} F {2 if fp_hit else 4:x}"))
    else:
        below = hashlib.sha256(img[:-1]).hexdigest()
        cases.append(("pass", n, bytes.fromhex(pinned), f"{pinned} P 0"))
        cases.append(("wrong-digest", n, b"\x5a" * 32, f"{pinned} F 1"))
        cases.append(("declared-above", n + 1, bytes.fromhex(pinned), f"{pinned} F 8"))
        cases.append(("declared-below", n - 1, bytes.fromhex(below), f"{below} F 4"))
        cases.append(("pass-again", n, bytes.fromhex(pinned), f"{pinned} P 0"))

    fails = 0
    for name, declared, digest, expect in cases:
        if not run_case(fd, name, declared, digest, expect, args.timeout):
            fails += 1
    os.close(fd)
    print(f"MODEL_END_HOST={'PASS' if fails == 0 else 'FAIL'} cases={len(cases)} fails={fails} port={args.port}")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
