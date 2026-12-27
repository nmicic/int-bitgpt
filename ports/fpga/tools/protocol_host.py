#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Host for the Int-BitGPT serial protocol, PROTOCOL.md version 1.0.

F7 step 1.  This is the first host that speaks the F6 wire contract to real
silicon: the SLIP framing, the TYPE/SEQ/LEN/PAYLOAD/CRC16 layout and the
CRC-16/CCITT-FALSE of PROTOCOL.md section 2, the command and reply tables of
section 7, the model load and the RUN sequence of section 8, the error codes
of section 9, and the host timeouts of section 12.  Every citation below
names a section or a field rather than a line, so none of them goes stale
when PROTOCOL.md is edited.

Standard library only.  pyserial is not imported even when it is installed:
the port is opened the way ports/fpga/tools/model_end_host.py opens it, which
is the path already proven on this board's FT231X bridge.

Every subcommand writes a timestamped hex transcript of both directions and
prints its path.  The exit code is 0 only when every check the subcommand
makes passed.

Subcommands
    selftest   CRC and SLIP known answers; no port is opened
    hello      HELLO, and check HELLO_ACK against the pinned identity
    status     STATUS, and decode STATUS_REP
    reset      RESET
    load       MODEL_BEGIN / MODEL_CHUNK* / MODEL_END for a packed image
    run        one RUN
    vectors    the run records of an engine_vectors.txt, over RUN
    replay     a protocol_vectors.txt transcript, frame for frame
    silicon    all of the above in one sequence, and one F7_SILICON line

`make f7-selftest` runs the selftest and `make f7-silicon` loads the pinned
bitstream and runs `silicon`; F7_SILICON.md is the record of what they proved.
"""

import argparse
import hashlib
import json
import os
import select
import statistics
import sys
import termios
import time

# --------------------------------------------------------------- constants

# The SLIP symbols of PROTOCOL.md section 2.
END, ESC, ESC_END, ESC_ESC = 0xC0, 0xDB, 0xDC, 0xDD

# The message tables of PROTOCOL.md section 7: host to device, then device to
# host.
T_HELLO, T_MODEL_BEGIN, T_MODEL_CHUNK, T_MODEL_END = 0x01, 0x02, 0x03, 0x04
T_RUN, T_STATUS, T_RESET, T_ABORT = 0x05, 0x06, 0x07, 0x08
R_HELLO_ACK, R_ACK, R_RESULT = 0x81, 0x82, 0x83
R_STATUS_REP, R_ERR, R_BUSY = 0x84, 0x85, 0x86

TYPE_NAMES = {
    T_HELLO: "HELLO", T_MODEL_BEGIN: "MODEL_BEGIN", T_MODEL_CHUNK: "MODEL_CHUNK",
    T_MODEL_END: "MODEL_END", T_RUN: "RUN", T_STATUS: "STATUS", T_RESET: "RESET",
    T_ABORT: "ABORT", R_HELLO_ACK: "HELLO_ACK", R_ACK: "ACK", R_RESULT: "RESULT",
    R_STATUS_REP: "STATUS_REP", R_ERR: "ERR", R_BUSY: "BUSY",
}

ERR_NAMES = {                                              # PROTOCOL.md section 9
    0x01: "ERR_VERSION", 0x02: "ERR_BAD_TYPE", 0x03: "ERR_BAD_LENGTH",
    0x04: "ERR_BAD_STATE", 0x05: "ERR_BAD_OFFSET", 0x06: "ERR_IMAGE_LENGTH",
    0x07: "ERR_IMAGE_HASH", 0x08: "ERR_FINGERPRINT", 0x09: "ERR_BAD_OP",
    0x0A: "ERR_BAD_WIDTH", 0x0B: "ERR_OPERAND_RANGE", 0x0C: "ERR_NO_RUN",
    0x0D: "ERR_INTERNAL", 0x0E: "ERR_IMAGE_IDENTITY", 0x0F: "ERR_RUN_ENDED",
    0x10: "ERR_RUN_ID_REUSE", 0x11: "ERR_NOT_NEGOTIATED", 0x12: "ERR_BAD_RUN_ID",
}
E_BAD_OP, E_BAD_WIDTH = 0x09, 0x0A

STATE_NAMES = {0: "IDLE", 1: "LOADING", 2: "READY", 3: "RUNNING", 4: "FAULT"}
OUTCOME_NAMES = {0: "EMPTY", 1: "PENDING", 2: "RESULT", 3: "ERR_INTERNAL", 4: "ABORTED"}

# PROTOCOL.md section 5.  Protocol op codes are their own namespace; the device
# maps them to the model token ids {4,5,6,10,11} and rejects raw token ids.
OP_CODES = {"and": 0x20, "or": 0x21, "xor": 0x22, "add": 0x23, "sub": 0x24}
OP_NAMES = {v: k.upper() for k, v in OP_CODES.items()}
TOKEN_TO_OP = {4: 0x20, 5: 0x21, 6: 0x22, 10: 0x23, 11: 0x24}

CLOCK_HZ = 50_000_000
# The MODEL_CHUNK and HELLO_ACK rows of PROTOCOL.md section 7.
MAX_CHUNK_DATA = 246

# Host timeouts, PROTOCOL.md section 12.
TMO_DEFAULT = 0.250
TMO_MODEL_END = 0.500
TMO_RUN_ACK = 0.250


def run_terminal_timeout(width):
    """RUN's terminal response, PROTOCOL.md section 12:
    max(2000, 200 + 171 * width) ms."""
    return max(2000.0, 200.0 + 171.0 * width) / 1000.0


# The identity the F6 build pins (build/development/f6/include/*.vh, and
# ports/fpga/image_identity.json which the F2 gate generates them from).
EXPECT = {
    "model_id": "int-bitgpt-alu-d32-relu-s1337-v1",
    "major": 1, "minor": 0,
    "build_id": "088b2d518138360c",
    "fingerprint": "85a1925897161e9b",
    "image_bytes": 27312,
    "image_sha256": "a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b",
    "max_chunk": 246,
    "clock_hz": 50000000,
    "baud": 115200,
}
BUILD_ID_MANIFEST = (
    "int-bitgpt-protocol/1.0 model={model_id} image_sha256={image_sha256} "
    "image_bytes={image_bytes} fingerprint={fingerprint} clock_hz={clock_hz} "
    "baud={baud}\n"
)

# What the board and the configuration must be, for the `silicon` subcommand.
# The detect fields are `openFPGALoader -b icepi-zero --detect` output; the
# bitstream is the F6 gate's own route-seed1-a.bit (F6_PROTOCOL.md, "The
# board", and BOARD.md).
PINNED_IDCODE = "0x41111043"
PINNED_DEVICE = "LFE5U-25"
PINNED_BITSTREAM = "f29f1cf20d66ff6f9f52f695ccf9264c4934433dc41f096bf2beb3b97d3f2a23"

# The counts silicon has to reproduce for `silicon` to print a PASS, all of
# them pinned by the F6 gate: vectors, protocol_cases, protocol_frames and the
# three run spans come from the F6_GATE line quoted in F6_PROTOCOL.md, the
# chunk count from IMAGE.md's 27,312-byte image at 246 data bytes a chunk
# (111 x 246 + 6), and the drivable count from the nine `run` records of
# engine_vectors.txt, which are the only vectors PROTOCOL.md reaches.
PINNED_VECTORS_TOTAL = 1894
PINNED_VECTORS_DRIVABLE = 9
PINNED_REPLAY_CASES = 125
PINNED_REPLAY_DRIVEN = 122
PINNED_REPLAY_FRAMES = 475
PINNED_CHUNKS = 112
PINNED_RUN_CYCLES = {8: 33553066, 16: 67762474, 64: 273067592}

ZERO_HASH = "00" * 32


# --------------------------------------------------------------- primitives

def crc16(data):
    """CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection, no final
    XOR, over TYPE|SEQ|LEN|PAYLOAD before escaping (PROTOCOL.md section 2).
    crc16(b"") == 0xFFFF, crc16(b"123456789") == 0x29B1."""
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def slip_encode(frame):
    """RFC 1055 escaping plus the trailing END (PROTOCOL.md section 2)."""
    out = bytearray()
    for b in frame:
        if b == END:
            out += bytes((ESC, ESC_END))
        elif b == ESC:
            out += bytes((ESC, ESC_ESC))
        else:
            out.append(b)
    out.append(END)
    return bytes(out)


def slip_decode(wire):
    """Unescape one frame's wire bytes.  A trailing END is stripped; an ESC
    followed by anything else raises."""
    out = bytearray()
    esc = False
    for b in wire:
        if esc:
            if b == ESC_END:
                out.append(END)
            elif b == ESC_ESC:
                out.append(ESC)
            else:
                raise ValueError(f"ESC followed by 0x{b:02x}")
            esc = False
        elif b == ESC:
            esc = True
        elif b == END:
            break
        else:
            out.append(b)
    if esc:
        raise ValueError("frame ends with a dangling ESC")
    return bytes(out)


def build_frame(ftype, seq, payload=b""):
    """TYPE(1) SEQ(1) LEN(2 BE) PAYLOAD CRC16(2 BE), then SLIP: the unescaped
    frame layout of PROTOCOL.md section 2."""
    if len(payload) > 250:
        raise ValueError(
            f"payload {len(payload)} exceeds LEN 250 (PROTOCOL.md section 2)")
    body = bytes((ftype, seq)) + len(payload).to_bytes(2, "big") + payload
    return slip_encode(body + crc16(body).to_bytes(2, "big"))


class Frame:
    """One decoded device frame."""

    def __init__(self, wire, t_first, t_last):
        self.wire = bytes(wire)
        self.t_first = t_first
        self.t_last = t_last
        self.dec = slip_decode(wire)
        self.ok = len(self.dec) >= 6
        self.type = self.dec[0] if self.ok else None
        self.seq = self.dec[1] if self.ok else None
        self.len = int.from_bytes(self.dec[2:4], "big") if self.ok else None
        self.payload = self.dec[4:-2] if self.ok else b""
        self.crc = int.from_bytes(self.dec[-2:], "big") if self.ok else None
        self.crc_ok = self.ok and self.crc == crc16(self.dec[:-2])
        self.len_ok = self.ok and self.len + 6 == len(self.dec)

    @property
    def name(self):
        return TYPE_NAMES.get(self.type, f"0x{self.type:02x}" if self.ok else "<short>")

    def describe(self):
        if not self.ok:
            return f"<{len(self.dec)} decoded bytes, short>"
        s = f"{self.name} seq=0x{self.seq:02x} len={self.len}"
        if not self.crc_ok:
            s += " CRC-BAD"
        if not self.len_ok:
            s += " LEN-BAD"
        if self.type == R_ERR and len(self.payload) == 7:
            code = self.payload[0]
            s += (f" code=0x{code:02x} {ERR_NAMES.get(code, '?')}"
                  f" detail=0x{int.from_bytes(self.payload[1:3], 'big'):04x}"
                  f" run_id=0x{int.from_bytes(self.payload[3:7], 'big'):08x}")
        return s


def hexs(data):
    return " ".join(f"{b:02x}" for b in data)


# ------------------------------------------------------------------- link

class Transcript:
    def __init__(self, path, argv):
        self.path = path
        self.t0 = time.monotonic()
        self.fh = open(path, "w")
        self.fh.write(f"# int-bitgpt protocol host transcript\n")
        self.fh.write(f"# started {time.strftime('%Y-%m-%dT%H:%M:%S%z')}\n")
        self.fh.write(f"# argv {' '.join(argv)}\n")
        self.fh.write(f"# columns: [seconds since start] DIR nbytes: hex bytes\n")

    def stamp(self):
        return time.monotonic() - self.t0

    def note(self, text):
        self.fh.write(f"[{self.stamp():11.6f}] # {text}\n")
        self.fh.flush()

    def wire(self, direction, data, t=None):
        t = self.stamp() if t is None else t - self.t0
        self.fh.write(f"[{t:11.6f}] {direction} {len(data):4d}: {hexs(data)}\n")
        self.fh.flush()

    def close(self):
        self.fh.write(f"[{self.stamp():11.6f}] # end of transcript\n")
        self.fh.close()


class Link:
    """The FT231X port, opened exactly as model_end_host.py opens it: raw
    8N1, CLOCAL, no flow control, no parity.  Reads go through select so a
    timeout is a timeout and not a blocked process."""

    def __init__(self, path, baud, log):
        speed = getattr(termios, f"B{baud}", None)
        if speed is None:
            raise SystemExit(f"baud {baud} has no termios constant")
        self.log = log
        self.baud = baud
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        attrs = termios.tcgetattr(self.fd)
        attrs[0] = 0                                     # iflag: raw
        attrs[1] = 0                                     # oflag: raw
        attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL   # 8N1, no flow
        attrs[3] = 0                                     # lflag: non-canonical
        attrs[4] = speed
        attrs[5] = speed
        attrs[6][termios.VMIN] = 0
        attrs[6][termios.VTIME] = 0
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        termios.tcflush(self.fd, termios.TCIOFLUSH)
        os.set_blocking(self.fd, True)
        self.buf = bytearray()
        self.log.note(f"port {path} open at {baud} 8N1, raw, no flow control")

    def close(self):
        os.close(self.fd)

    def flush_input(self):
        termios.tcflush(self.fd, termios.TCIFLUSH)
        self.buf.clear()

    def write(self, data):
        t = time.monotonic()
        self.log.wire("TX", data, t)
        n = 0
        while n < len(data):
            n += os.write(self.fd, data[n:])
        return t

    def _pump(self, timeout):
        """Wait up to timeout for bytes; append them.  Returns arrival time or None."""
        ready, _, _ = select.select([self.fd], [], [], timeout)
        if not ready:
            return None
        t = time.monotonic()
        chunk = os.read(self.fd, 4096)
        if not chunk:
            return None
        self.log.wire("RX", chunk, t)
        self.buf += chunk
        return t

    def drain(self, window):
        """Collect whatever arrives within `window` seconds.  Returns the bytes
        appended to the buffer during the window."""
        before = len(self.buf)
        deadline = time.monotonic() + window
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                break
            self._pump(left)
        return bytes(self.buf[before:])

    def read_frame(self, timeout):
        """One device frame, or None on timeout.  Leading and repeated END
        bytes are empty frames, which PROTOCOL.md section 2 says produce no
        reply, so they are skipped."""
        deadline = time.monotonic() + timeout
        t_first = None
        while True:
            while self.buf and self.buf[0] == END:
                del self.buf[0]
            if END in self.buf:
                idx = self.buf.index(END)
                wire = bytes(self.buf[:idx + 1])
                del self.buf[:idx + 1]
                if t_first is None:
                    t_first = time.monotonic()
                return Frame(wire, t_first, time.monotonic())
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            t = self._pump(left)
            if t is not None and t_first is None and self.buf:
                t_first = t


# ------------------------------------------------------------------ device

class Device:
    """Stop-and-wait host state: one command outstanding
    (PROTOCOL.md section 8, "Stop and wait")."""

    def __init__(self, link, log, verbose=True):
        self.link = link
        self.log = log
        self.seq = 0
        self.verbose = verbose
        self.checks = 0
        self.failures = []

    def next_seq(self):
        self.seq = (self.seq + 1) & 0xFF
        return self.seq

    def check(self, ok, what, got=None, want=None):
        self.checks += 1
        if not ok:
            detail = what if got is None else f"{what}: got {got}, expected {want}"
            self.failures.append(detail)
            self.log.note(f"FAIL {detail}")
            if self.verbose:
                print(f"  FAIL {detail}")
        return ok

    def command(self, ftype, payload=b"", timeout=TMO_DEFAULT, seq=None, expect_reply=True):
        """Send one command, return (frame|None, latency seconds)."""
        s = self.next_seq() if seq is None else seq
        frame = build_frame(ftype, s, payload)
        self.log.note(f"-> {TYPE_NAMES.get(ftype, ftype)} seq=0x{s:02x} len={len(payload)}")
        t0 = self.link.write(frame)
        if not expect_reply:
            return None, 0.0
        rep = self.link.read_frame(timeout)
        t1 = time.monotonic()
        if rep is None:
            self.log.note(f"<- timeout after {timeout * 1000:.1f} ms")
            return None, t1 - t0
        self.log.note(f"<- {rep.describe()}  ({(rep.t_first - t0) * 1000:.2f} ms to first byte)")
        return rep, rep.t_first - t0

    # -- individual commands ------------------------------------------------

    def hello(self, major=1, minor=0):
        return self.command(T_HELLO, bytes((major, minor)))

    def status(self):
        return self.command(T_STATUS)

    def reset(self):
        return self.command(T_RESET)


def parse_hello_ack(payload):
    """HELLO_ACK, PROTOCOL.md section 7 -- major(1) minor(1) build id(8)
    fingerprint(8) image length(4) image sha256(32) max chunk(2) clock hz(4)
    baud(4) = 64."""
    if len(payload) != 64:
        return None
    return {
        "major": payload[0],
        "minor": payload[1],
        "build_id": payload[2:10].hex(),
        "fingerprint": payload[10:18].hex(),
        "image_bytes": int.from_bytes(payload[18:22], "big"),
        "image_sha256": payload[22:54].hex(),
        "max_chunk": int.from_bytes(payload[54:56], "big"),
        "clock_hz": int.from_bytes(payload[56:60], "big"),
        "baud": int.from_bytes(payload[60:64], "big"),
    }


def parse_status_rep(payload):
    """STATUS_REP, PROTOCOL.md section 7 -- state(1) model loaded(1)
    bytes received(4) image hash(32) token index(4) run_id(4) outcome(1) = 47."""
    if len(payload) != 47:
        return None
    return {
        "state": payload[0],
        "state_name": STATE_NAMES.get(payload[0], "?"),
        "model_loaded": payload[1],
        "bytes_received": int.from_bytes(payload[2:6], "big"),
        "image_hash": payload[6:38].hex(),
        "token_index": int.from_bytes(payload[38:42], "big"),
        "run_id": int.from_bytes(payload[42:46], "big"),
        "outcome": payload[46],
        "outcome_name": OUTCOME_NAMES.get(payload[46], "?"),
    }


def parse_result(payload):
    """RESULT, PROTOCOL.md section 7 -- run_id(4) op(1) width(1) flags(1)
    result(8) tokens(4) cycles(8) = 27."""
    if len(payload) != 27:
        return None
    return {
        "run_id": int.from_bytes(payload[0:4], "big"),
        "op": payload[4],
        "width": payload[5],
        "flags": payload[6],
        "replayed": bool(payload[6] & 0x01),
        "ln_degenerate": bool(payload[6] & 0x02),
        "result": int.from_bytes(payload[7:15], "big"),
        "tokens": int.from_bytes(payload[15:19], "big"),
        "cycles": int.from_bytes(payload[19:27], "big"),
    }


def parse_err(payload):
    if len(payload) != 7:
        return None
    return {
        "code": payload[0],
        "name": ERR_NAMES.get(payload[0], "?"),
        "detail": int.from_bytes(payload[1:3], "big"),
        "run_id": int.from_bytes(payload[3:7], "big"),
    }


# ---------------------------------------------------------------- selftest

def cmd_selftest(args, log):
    fails = 0

    def ck(name, got, want):
        nonlocal fails
        ok = got == want
        print(f"  {'PASS' if ok else 'FAIL'} {name}: got {got!r}, expected {want!r}")
        log.note(f"selftest {name} {'PASS' if ok else 'FAIL'} got={got!r} want={want!r}")
        if not ok:
            fails += 1

    print("CRC-16/CCITT-FALSE (PROTOCOL.md section 2)")
    ck("crc16(b'') == 0xFFFF", f"0x{crc16(b''):04X}", "0xFFFF")
    ck("crc16(b'123456789') == 0x29B1", f"0x{crc16(b'123456789'):04X}", "0x29B1")

    print("SLIP escaping (PROTOCOL.md section 2)")
    ck("encode(C0)", hexs(slip_encode(bytes([END]))), "db dc c0")
    ck("encode(DB)", hexs(slip_encode(bytes([ESC]))), "db dd c0")
    ck("encode(DC DD)", hexs(slip_encode(bytes([ESC_END, ESC_ESC]))), "dc dd c0")
    ck("decode(db dc)", hexs(slip_decode(bytes([ESC, ESC_END, END]))), "c0")
    ck("decode(db dd)", hexs(slip_decode(bytes([ESC, ESC_ESC, END]))), "db")

    print("SLIP round trip over every byte value and a random-ish blob")
    allbytes = bytes(range(256))
    ck("round trip 0..255", slip_decode(slip_encode(allbytes)) == allbytes, True)
    ck("0..255 escapes to 258 wire bytes", len(slip_encode(allbytes)), 259)
    blob = hashlib.sha256(b"int-bitgpt").digest() * 8
    ck("round trip sha blob", slip_decode(slip_encode(blob)) == blob, True)

    print("Frame layout against the F6 gate's own transcript "
          "(build/development/f6/protocol_vectors.txt)")
    # Independent known answers: these three frames are byte strings the F6
    # gate generated and pinned, CRC included, so agreeing with them checks
    # this host's CRC, its header order and its escaping at once.
    ck("HELLO seq=0xe0 (case b/hello_after_reset)",
       hexs(build_frame(T_HELLO, 0xE0, bytes((1, 0)))), "01 e0 00 02 01 00 2d ed c0")
    ck("STATUS seq=0xc8 (case d/running_status_pending)",
       hexs(build_frame(T_STATUS, 0xC8)), "06 c8 00 00 2c 0f c0")
    ck("RESET seq=0xe2 (case d/loading_reset)",
       hexs(build_frame(T_RESET, 0xE2)), "07 e2 00 00 1b bc c0")
    ck("ABORT seq=0xd2 target 0x11110004 (case h/abort_match_running)",
       hexs(build_frame(T_ABORT, 0xD2, bytes.fromhex("11110004"))),
       "08 d2 00 04 11 11 00 04 de ab c0")
    ck("RUN seq=0xd6 w8 ADD (case h/run_w8_after_abort)",
       hexs(build_frame(T_RUN, 0xD6, bytes.fromhex(
           "11110005" "23" "08" "00000000000000a5" "000000000000003c"))),
       "05 d6 00 16 11 11 00 05 23 08 00 00 00 00 00 00 00 a5 00 00 00 00 "
       "00 00 00 3c a3 ac c0")
    # An escaped payload byte: the transcript's chunk at case d/running_chunk
    # carries 0xC0 in the image header and it travels as db dc.
    ck("payload 0xC0 escapes to db dc",
       hexs(build_frame(T_MODEL_CHUNK, 0x00, b"\x00\x00\x00\x00\xc0\xdb"))[:29],
       "03 00 00 06 00 00 00 00 db dc")
    f = build_frame(T_HELLO, 0x01, bytes((1, 0)))
    d = slip_decode(f)
    ck("HELLO decodes to 8 bytes", len(d), 8)
    ck("HELLO CRC verifies", crc16(d[:-2]), int.from_bytes(d[-2:], "big"))

    print("build id derivation (PROTOCOL.md section 4, "
          "f2_gate.py protocol_build_id)")
    manifest = BUILD_ID_MANIFEST.format(**EXPECT)
    ck("build id", hashlib.sha256(manifest.encode()).hexdigest()[:16], EXPECT["build_id"])

    print("host timeout rule (PROTOCOL.md section 12)")
    ck("width 8", f"{run_terminal_timeout(8) * 1000:.0f}", "2000")
    ck("width 16", f"{run_terminal_timeout(16) * 1000:.0f}", "2936")
    ck("width 64", f"{run_terminal_timeout(64) * 1000:.0f}", "11144")

    print(f"SELFTEST={'PASS' if fails == 0 else 'FAIL'} fails={fails}")
    return 1 if fails else 0


# ------------------------------------------------------------ subcommands

def report_hello(dev, rep):
    if rep is None:
        dev.check(False, "HELLO_ACK did not arrive")
        return None
    dev.check(rep.type == R_HELLO_ACK, "reply type", rep.name, "HELLO_ACK")
    dev.check(rep.crc_ok, "HELLO_ACK CRC")
    dev.check(rep.len_ok, "HELLO_ACK LEN agrees with the frame")
    fields = parse_hello_ack(rep.payload)
    if fields is None:
        dev.check(False, "HELLO_ACK payload size", len(rep.payload), 64)
        return None
    print("  HELLO_ACK field                observed                                                          expected           ok")
    rows = [
        ("major", fields["major"], EXPECT["major"]),
        ("minor", fields["minor"], EXPECT["minor"]),
        ("build id", fields["build_id"], EXPECT["build_id"]),
        ("expected fingerprint", fields["fingerprint"], EXPECT["fingerprint"]),
        ("expected image length", fields["image_bytes"], EXPECT["image_bytes"]),
        ("expected image sha256", fields["image_sha256"], EXPECT["image_sha256"]),
        ("max chunk data", fields["max_chunk"], EXPECT["max_chunk"]),
        ("clock Hz", fields["clock_hz"], EXPECT["clock_hz"]),
        ("baud", fields["baud"], EXPECT["baud"]),
    ]
    for name, got, want in rows:
        ok = got == want
        dev.check(ok, f"HELLO_ACK {name}", got, want)
        print(f"  {name:<28} {str(got):<65} {str(want):<18} {'yes' if ok else 'NO'}")
    return fields


def report_status(dev, rep):
    if rep is None:
        dev.check(False, "STATUS_REP did not arrive")
        return None
    dev.check(rep.type == R_STATUS_REP, "reply type", rep.name, "STATUS_REP")
    dev.check(rep.crc_ok, "STATUS_REP CRC")
    st = parse_status_rep(rep.payload)
    if st is None:
        dev.check(False, "STATUS_REP payload size", len(rep.payload), 47)
        return None
    print("  STATUS_REP field               observed")
    print(f"  {'state':<28} {st['state']} {st['state_name']}")
    print(f"  {'model loaded':<28} {st['model_loaded']}")
    print(f"  {'bytes received':<28} {st['bytes_received']}")
    print(f"  {'image hash':<28} {st['image_hash']}")
    print(f"  {'token index':<28} {st['token_index']}")
    print(f"  {'run_id':<28} 0x{st['run_id']:08x}")
    print(f"  {'outcome':<28} {st['outcome']} {st['outcome_name']}")
    return st


def cmd_hello(args, dev, log):
    rep, dt = dev.hello()
    print(f"HELLO -> reply in {dt * 1000:.2f} ms")
    report_hello(dev, rep)
    return rep


def cmd_status(args, dev, log):
    rep, dt = dev.status()
    print(f"STATUS -> reply in {dt * 1000:.2f} ms")
    return report_status(dev, rep)


def cmd_reset(args, dev, log):
    rep, dt = dev.reset()
    print(f"RESET -> reply in {dt * 1000:.2f} ms")
    if rep is None:
        dev.check(False, "RESET reply did not arrive")
        return None
    dev.check(rep.type == R_ACK, "reply type", rep.name, "ACK")
    dev.check(rep.crc_ok, "ACK CRC")
    dev.check(len(rep.payload) == 0, "ACK payload size", len(rep.payload), 0)
    print(f"  {rep.describe()}")
    return rep


def negotiate(dev, log, quiet=True):
    """HELLO before anything the negotiation latch gates: while that latch is
    clear, PROTOCOL.md section 13 has every command but HELLO, STATUS and
    RESET answer ERR_NOT_NEGOTIATED.  Retransmitting a HELLO is always safe
    (section 11, "Which commands are safe to retransmit blindly")."""
    rep, dt = dev.hello()
    if rep is None or rep.type != R_HELLO_ACK:
        dev.check(False, "negotiation HELLO was not answered with a HELLO_ACK")
        return False
    if not quiet:
        print(f"  negotiated in {dt * 1000:.2f} ms")
    log.note(f"negotiated: HELLO_ACK in {dt * 1000:.2f} ms")
    return True


def cmd_load(args, dev, log):
    with open(args.image, "rb") as fh:
        img = fh.read()
    digest = hashlib.sha256(img).digest()
    print(f"image {args.image}: {len(img)} bytes, sha256 {digest.hex()}")
    dev.check(len(img) == EXPECT["image_bytes"], "image length",
              len(img), EXPECT["image_bytes"])
    dev.check(digest.hex() == EXPECT["image_sha256"], "image sha256",
              digest.hex(), EXPECT["image_sha256"])
    if not negotiate(dev, log):
        return None

    # MODEL_BEGIN: image length(4) + SHA-256(32) -- PROTOCOL.md section 7
    t0 = time.monotonic()
    rep, dt = dev.command(T_MODEL_BEGIN, len(img).to_bytes(4, "big") + digest)
    if rep is None or rep.type != R_ACK:
        dev.check(False, "MODEL_BEGIN was not ACKed",
                  rep.describe() if rep else "<timeout>", "ACK")
        return None
    print(f"MODEL_BEGIN ACK in {dt * 1000:.2f} ms")

    # MODEL_CHUNK: offset(4) + 1..246 data bytes -- PROTOCOL.md section 7
    chunk = min(args.chunk, MAX_CHUNK_DATA)
    lat = []
    off = 0
    nchunks = 0
    while off < len(img):
        data = img[off:off + chunk]
        rep, dt = dev.command(T_MODEL_CHUNK, off.to_bytes(4, "big") + data)
        nchunks += 1
        if rep is None or rep.type != R_ACK:
            dev.check(False, f"MODEL_CHUNK at offset {off} was not ACKed",
                      rep.describe() if rep else "<timeout>", "ACK")
            return None
        # The wire time of the frame this host just handed to the driver: a
        # 250-byte payload plus header, CRC, escapes and END at 10 bits/byte.
        wirebytes = len(build_frame(T_MODEL_CHUNK, 0, off.to_bytes(4, "big") + data))
        out_ms = wirebytes * 10.0 / dev.link.baud * 1000.0
        back_ms = 7 * 10.0 / dev.link.baud * 1000.0     # the ACK is 6 bytes + END
        lat.append((off, len(data), dt * 1000.0, dt * 1000.0 - out_ms - back_ms))
        off += len(data)
    print(f"MODEL_CHUNK: {nchunks} chunks of at most {chunk} data bytes")

    rep, dt = dev.command(T_MODEL_END, timeout=TMO_MODEL_END)
    if rep is None or rep.type != R_ACK:
        dev.check(False, "MODEL_END was not ACKed",
                  rep.describe() if rep else "<timeout>", "ACK")
        return None
    print(f"MODEL_END ACK in {dt * 1000:.2f} ms")
    total = time.monotonic() - t0

    rtt = [x[2] for x in lat]
    adj = [x[3] for x in lat]
    print(f"load complete: {len(img)} bytes in {total:.3f} s "
          f"({len(img) * 8 / total / 1000:.1f} kbit/s payload)")
    print("  per-chunk ACK latency, host round trip (write() to the ACK's first byte here):")
    print(f"    min {min(rtt):8.3f} ms   median {statistics.median(rtt):8.3f} ms   "
          f"max {max(rtt):8.3f} ms")
    print("  the same, less the nominal wire time of the chunk out and the ACK back:")
    print(f"    min {min(adj):8.3f} ms   median {statistics.median(adj):8.3f} ms   "
          f"max {max(adj):8.3f} ms")
    print(f"    as 50 MHz cycles: min {min(adj) * 50000:.0f}  "
          f"median {statistics.median(adj) * 50000:.0f}  max {max(adj) * 50000:.0f}")
    print("  NOTE: this is a host-observed round trip through the FT231X and the")
    print("  macOS driver's latency timer.  The F6 gate's chunk_ack_latency of")
    print("  295-7731 cycles is measured on the device's own wire edges in")
    print("  simulation (PROTOCOL.md section 1) and is a different quantity.")
    log.note(f"load: {nchunks} chunks, {total:.3f} s, rtt min/med/max "
             f"{min(rtt):.3f}/{statistics.median(rtt):.3f}/{max(rtt):.3f} ms")
    return {"chunks": nchunks, "seconds": total, "rtt": rtt, "adj": adj}


def do_run(dev, log, run_id, op, width, a, b, label=""):
    """One RUN transaction.  Returns a dict with the outcome and timings."""
    # RUN payload, PROTOCOL.md section 7.
    payload = (run_id.to_bytes(4, "big") + bytes((op, width)) +
               a.to_bytes(8, "big") + b.to_bytes(8, "big"))
    t0 = time.monotonic()
    rep, dt_ack = dev.command(T_RUN, payload, timeout=TMO_RUN_ACK)
    out = {"run_id": run_id, "op": op, "width": width, "a": a, "b": b,
           "label": label, "ack_ms": dt_ack * 1000.0, "terminal": None,
           "err": None, "result": None, "total_ms": None}
    if rep is None:
        out["err"] = "no reply to RUN"
        return out
    if rep.type == R_ERR:
        out["err"] = parse_err(rep.payload)
        out["terminal"] = "ERR"
        out["total_ms"] = (time.monotonic() - t0) * 1000.0
        return out
    if rep.type == R_RESULT:
        # PROTOCOL.md section 12: a terminal response cancels the ACK timer.
        out["terminal"] = "RESULT"
        out["result"] = parse_result(rep.payload)
        out["total_ms"] = (rep.t_first - t0) * 1000.0
        out["crc_ok"] = rep.crc_ok
        return out
    if rep.type != R_ACK:
        out["err"] = f"RUN answered {rep.describe()}"
        return out
    term = dev.link.read_frame(run_terminal_timeout(width))
    if term is None:
        out["err"] = (f"no terminal response within "
                      f"{run_terminal_timeout(width) * 1000:.0f} ms")
        out["total_ms"] = (time.monotonic() - t0) * 1000.0
        return out
    log.note(f"<- {term.describe()}  ({(term.t_first - t0) * 1000:.2f} ms after the RUN)")
    out["total_ms"] = (term.t_first - t0) * 1000.0
    out["crc_ok"] = term.crc_ok
    if term.type == R_RESULT:
        out["terminal"] = "RESULT"
        out["result"] = parse_result(term.payload)
    elif term.type == R_ERR:
        out["terminal"] = "ERR"
        out["err"] = parse_err(term.payload)
    else:
        out["terminal"] = term.name
        out["err"] = f"terminal response is {term.describe()}"
    return out


def cmd_run(args, dev, log):
    if not negotiate(dev, log):
        return None
    op = OP_CODES[args.op]
    a = int(args.a, 16) if isinstance(args.a, str) else args.a
    b = int(args.b, 16) if isinstance(args.b, str) else args.b
    run_id = args.run_id if args.run_id else 0xF7000001
    print(f"RUN run_id=0x{run_id:08x} op=0x{op:02x} {args.op.upper()} "
          f"width={args.width} a=0x{a:016x} b=0x{b:016x}")
    r = do_run(dev, log, run_id, op, args.width, a, b)
    print(f"  ACK in {r['ack_ms']:.2f} ms")
    if r["result"]:
        res = r["result"]
        print(f"  RESULT after {r['total_ms']:.1f} ms: result=0x{res['result']:016x} "
              f"tokens={res['tokens']} flags=0x{res['flags']:02x} cycles={res['cycles']} "
              f"({res['cycles'] / CLOCK_HZ * 1000:.1f} ms of device time)")
        dev.check(res["run_id"] == run_id, "RESULT run_id",
                  f"0x{res['run_id']:08x}", f"0x{run_id:08x}")
        dev.check(res["op"] == op, "RESULT op", res["op"], op)
        dev.check(res["width"] == args.width, "RESULT width", res["width"], args.width)
        dev.check(res["tokens"] == 1 + 3 * args.width, "RESULT tokens (1 + 3*width)",
                  res["tokens"], 1 + 3 * args.width)
    else:
        dev.check(False, f"RUN did not produce a RESULT: {r['err']}")
    return r


# ------------------------------------------------------------- engine vectors

def parse_engine_vectors(path):
    """The run records of an engine_vectors.txt.  run_vec() in
    tools/fpga_vectors.c emits
        run <name> <op token> <a> <b> <width> <fault> <result> <tokens> <chk>
            <degenerate> <ring>
    with a, b, result as 32 hex digits (a 128-bit fixed_t, of which the low 64
    bits carry the operand)."""
    header = None
    runs = []
    kinds = {}
    with open(path) as fh:
        for lineno, line in enumerate(fh, 1):
            line = line.strip()
            if not line:
                continue
            if line.startswith("F6_VECTORS"):
                header = line
                continue
            t = line.split()
            kinds[t[0]] = kinds.get(t[0], 0) + 1
            if t[0] != "run":
                continue
            runs.append({
                "line": lineno,
                "name": t[1],
                "op_token": int(t[2]),
                "a": int(t[3], 16) & 0xFFFFFFFFFFFFFFFF,
                "b": int(t[4], 16) & 0xFFFFFFFFFFFFFFFF,
                "width": int(t[5]),
                "fault": int(t[6]),
                "result": int(t[7], 16) & 0xFFFFFFFFFFFFFFFF,
                "tokens": int(t[8]),
            })
    return header, runs, kinds


def cmd_vectors(args, dev, log):
    header, runs, kinds = parse_engine_vectors(args.file)
    total = sum(kinds.values())
    print(f"{args.file}: {total} vectors, {len(runs)} of them RUN-drivable")
    for k in sorted(kinds, key=lambda x: -kinds[x]):
        print(f"    {k:<8} {kinds[k]:5d}"
              + ("" if k == "run" else "   not reachable over the wire: RUN drives a whole"
                                       " run_op, and PROTOCOL.md defines no message for this unit"))
    log.note(f"vector kinds: {kinds}")
    if not negotiate(dev, log):
        return None

    rid = 0xF7000000
    rows = []
    for v in runs:
        rid += 1
        op = TOKEN_TO_OP.get(v["op_token"])
        # PROTOCOL.md section 5: a raw model token id has no protocol code,
        # so the host sends the token byte itself and the device must answer
        # ERR_BAD_OP.  A width outside 1..64 must answer ERR_BAD_WIDTH.
        sent_op = op if op is not None else v["op_token"]
        expect_err = None
        if op is None:
            expect_err = E_BAD_OP
        elif not (1 <= v["width"] <= 64):
            expect_err = E_BAD_WIDTH
        r = do_run(dev, log, rid, sent_op, v["width"], v["a"], v["b"], v["name"])
        ok = True
        if expect_err is not None:
            e = r["err"] if isinstance(r["err"], dict) else None
            ok = (r["terminal"] == "ERR" and e is not None and e["code"] == expect_err)
            dev.check(ok, f"{v['name']} expected {ERR_NAMES[expect_err]}",
                      (e["name"] if e else r["err"]), ERR_NAMES[expect_err])
            got = (e["name"] if e else str(r["err"]))
        else:
            res = r["result"]
            if res is None:
                ok = False
                dev.check(False, f"{v['name']} produced no RESULT: {r['err']}")
                got = str(r["err"])
            else:
                ok &= dev.check(res["result"] == v["result"], f"{v['name']} result",
                                f"0x{res['result']:016x}", f"0x{v['result']:016x}")
                ok &= dev.check(res["tokens"] == v["tokens"], f"{v['name']} tokens",
                                res["tokens"], v["tokens"])
                ok &= dev.check(res["op"] == op, f"{v['name']} echoed op", res["op"], op)
                ok &= dev.check(res["width"] == v["width"], f"{v['name']} echoed width",
                                res["width"], v["width"])
                ok &= dev.check(res["run_id"] == rid, f"{v['name']} echoed run_id",
                                f"0x{res['run_id']:08x}", f"0x{rid:08x}")
                ok &= dev.check(not res["replayed"], f"{v['name']} REPLAYED clear",
                                res["flags"], 0)
                ok &= dev.check(r["crc_ok"], f"{v['name']} RESULT CRC")
                got = f"0x{res['result']:016x} cycles={res['cycles']}"
        rows.append({"v": v, "r": r, "ok": ok, "got": got,
                     "expect_err": expect_err, "op": sent_op})
        state = "PASS" if ok else "FAIL"
        tmo = run_terminal_timeout(v["width"]) * 1000.0
        print(f"  {state} {v['name']:<18} op=0x{sent_op:02x} w={v['width']:<3} "
              f"{r['total_ms']:9.1f} ms  (timeout {tmo:.0f} ms)  {got}")

    passed = sum(1 for x in rows if x["ok"])
    print(f"\nVECTORS={'PASS' if passed == len(rows) else 'FAIL'} "
          f"drivable={len(rows)} pass={passed} fail={len(rows) - passed} "
          f"skipped={total - len(runs)}")

    print("\n  latency by width (wall time from the RUN's first wire byte to the")
    print("  terminal response's first wire byte, host-observed):")
    print(f"  {'width':>5} {'n':>3} {'min ms':>10} {'median ms':>10} {'max ms':>10} "
          f"{'timeout ms':>11} {'sim cycles':>12} {'sim ms':>9}")
    sim = PINNED_RUN_CYCLES
    bywidth = {}
    for x in rows:
        if x["expect_err"] is not None or x["r"]["result"] is None:
            continue
        bywidth.setdefault(x["v"]["width"], []).append(x["r"]["total_ms"])
    for w in sorted(bywidth):
        ms = bywidth[w]
        s = sim.get(w)
        print(f"  {w:>5} {len(ms):>3} {min(ms):>10.1f} {statistics.median(ms):>10.1f} "
              f"{max(ms):>10.1f} {run_terminal_timeout(w) * 1000:>11.0f} "
              f"{(str(s) if s else '-'):>12} {(f'{s / 50000:.1f}' if s else '-'):>9}")

    print("\n  device-reported cycles (RESULT's cycles field, "
          "PROTOCOL.md section 7):")
    for x in rows:
        if x["r"]["result"] is None:
            continue
        res = x["r"]["result"]
        print(f"    {x['v']['name']:<18} cycles={res['cycles']:>12}  "
              f"= {res['cycles'] / CLOCK_HZ * 1000:9.3f} ms of device time; "
              f"host measured {x['r']['total_ms']:9.1f} ms")
    return rows


# ------------------------------------------------------------ replay

class Case:
    def __init__(self, name, state, expect_reply, comment):
        self.name = name
        self.state = state
        self.expect_reply = expect_reply
        self.comment = comment
        self.steps = []


def parse_protocol_vectors(path):
    header = {}
    cases = []
    with open(path) as fh:
        for raw in fh:
            line = raw.rstrip("\n").rstrip("\r")
            if not line or line.startswith("#"):
                continue
            if line.startswith("F6_PROTOCOL_VECTORS "):
                for tok in line.split()[1:]:
                    if "=" in tok:
                        k, v = tok.split("=", 1)
                        header[k] = v
                continue
            comment = ""
            body = line
            i = body.find(" # ")
            if i >= 0:
                comment = body[i + 3:]
                body = body[:i]
            t = body.split()
            if not t:
                continue
            if t[0] == "case":
                kv = dict(x.split("=", 1) for x in t[2:] if "=" in x)
                cases.append(Case(t[1], kv.get("state"),
                                  kv.get("expect") == "reply", comment))
                continue
            c = cases[-1]
            if t[0] == "wait":
                c.steps.append(("wait", int(t[1])))
            elif t[0] == "run":
                kv = dict(x.split("=", 1) for x in t[2:] if "=" in x)
                c.steps.append(("run", {
                    "name": t[1],
                    "run_id": int(kv["run_id"], 16),
                    "op": int(kv["op"], 16),
                    "width": int(kv["width"]),
                    "a": int(kv["a"], 16),
                    "b": int(kv["b"], 16),
                    "result": int(kv["result"], 16),
                    "tokens": int(kv["tokens"]),
                    "flags": int(kv["flags"], 16),
                    "cycles_min": int(kv["cycles_min"]),
                    "cycles_max": int(kv["cycles_max"]),
                }))
            elif t[0] in ("tx", "rx"):
                if len(t) == 2 and t[1] == "-":
                    c.steps.append((t[0] + "_none", None))
                    continue
                toks = [-1 if x == "??" else int(x, 16) for x in t[1:]]
                if t[0] == "tx":
                    if any(x < 0 for x in toks):
                        raise ValueError(f"{c.name}: a wildcard on a tx line")
                    c.steps.append(("tx", bytes(toks)))
                else:
                    c.steps.append(("rx", decode_expect(toks)))
            else:
                raise ValueError(f"unknown transcript step {t[0]}")
    return header, cases


def decode_expect(toks):
    """decode_expect() in sim/protocol_tb.cpp.  Wire tokens with ?? standing
    for one decoded frame byte whose value cannot be known before the run."""
    out = []
    esc = False
    closed = False
    for t in toks:
        if closed:
            raise ValueError("token after the frame's END")
        if t < 0:
            if esc:
                raise ValueError("wildcard after an ESC")
            out.append(-1)
            continue
        if esc:
            if t == ESC_END:
                out.append(END)
            elif t == ESC_ESC:
                out.append(ESC)
            else:
                raise ValueError("ESC followed by neither ESC_END nor ESC_ESC")
            esc = False
        elif t == ESC:
            esc = True
        elif t == END:
            closed = True
        else:
            out.append(t)
    if not closed:
        raise ValueError("expected frame with no END")
    if esc:
        raise ValueError("trailing ESC")
    return out


def cmd_replay(args, dev, log):
    header, cases = parse_protocol_vectors(args.file)
    nframes = sum(1 for c in cases for s in c.steps if s[0] in ("tx", "rx"))
    print(f"{args.file}: {len(cases)} cases, {nframes} frames "
          f"(header says cases={header.get('cases')} frames={header.get('frames')})")
    dev.check(str(len(cases)) == header.get("cases"), "case count",
              len(cases), header.get("cases"))
    dev.check(str(nframes) == header.get("frames"), "frame count",
              nframes, header.get("frames"))

    # The transcript's first case assumes power-on state: IDLE, no model, the
    # negotiation latch clear, the replay slot empty.  RESET reaches exactly
    # that: PROTOCOL.md section 11 lists what a RESET discards and section 13
    # says it clears the latch.  So one is sent first, and it is not part of
    # the replay.
    print("  priming: RESET, to reach the transcript's assumed initial state")
    rep, _ = dev.reset()
    if rep is None or rep.type != R_ACK:
        dev.check(False, "the priming RESET was not ACKed")
        return None
    dev.link.drain(0.15)
    dev.link.flush_input()

    floor = args.silence_ms / 1000.0
    passed = failed = skipped = 0
    frames_ok = frames_seen = 0
    skips = []
    fails = []
    pending = None
    t_start = time.monotonic()
    for c in cases:
        if not any(s[0] in ("tx", "rx") for s in c.steps):
            skipped += 1
            skips.append((c.name, "puts nothing on the wire; it asserts what its "
                                  "comment says and has no frames to replay"))
            continue
        if dev.link.buf:
            dev.check(False, f"{c.name}: {len(dev.link.buf)} unread device bytes "
                             f"left over from the previous case")
        case_ok = True
        case_fail = None
        for kind, arg in c.steps:
            if kind == "tx":
                frames_seen += 1
                dev.link.write(arg)
                frames_ok += 1
            elif kind == "run":
                pending = arg
            elif kind in ("tx_none", "rx_none"):
                extra = dev.link.drain(min(floor, 0.02))
                if extra:
                    case_ok = False
                    case_fail = f"device emitted {len(extra)} byte(s) where none is expected"
                    break
            elif kind == "wait":
                # The transcript's window is device cycles.  On the wire a
                # window shorter than the USB latency timer cannot distinguish
                # silence from a reply not yet delivered, so it is widened.
                window = max(arg / CLOCK_HZ, floor)
                extra = dev.link.drain(window)
                if extra:
                    case_ok = False
                    case_fail = (f"device emitted {len(extra)} byte(s) during a "
                                 f"{window * 1000:.0f} ms silence window")
                    break
            elif kind == "rx":
                frames_seen += 1
                timeout = (pending["cycles_max"] / CLOCK_HZ + 2.0) if pending else 1.0
                f = dev.link.read_frame(timeout)
                if f is None:
                    case_ok = False
                    case_fail = f"no reply within {timeout * 1000:.0f} ms"
                    break
                ok, why = match_frame(f, arg, pending)
                if not ok:
                    case_ok = False
                    case_fail = why
                    break
                frames_ok += 1
                if f.ok and f.type == R_RESULT and pending:
                    res = parse_result(f.payload)
                    if not (pending["cycles_min"] <= res["cycles"] <= pending["cycles_max"]):
                        case_ok = False
                        case_fail = (f"cycles {res['cycles']} outside the transcript's "
                                     f"[{pending['cycles_min']}, {pending['cycles_max']}]")
                        break
                    pending = None
        if case_ok:
            passed += 1
        else:
            failed += 1
            fails.append((c.name, case_fail))
            print(f"  FAIL {c.name}: {case_fail}")
            log.note(f"case {c.name} FAIL {case_fail}")
            # resynchronize so one failure does not cascade
            dev.link.drain(0.2)
            dev.link.flush_input()
            pending = None
    elapsed = time.monotonic() - t_start

    dev.check(failed == 0, f"replay: {failed} case(s) failed")
    print(f"\nREPLAY={'PASS' if failed == 0 else 'FAIL'} cases={len(cases)} "
          f"replayed={passed + failed} pass={passed} fail={failed} skipped={skipped} "
          f"frames={frames_seen} frames_ok={frames_ok} seconds={elapsed:.1f}")
    if skips:
        print("  cases not replayable on hardware:")
        for name, why in skips:
            print(f"    {name}: {why}")
    return {"pass": passed, "fail": failed, "skipped": skipped,
            "frames": frames_seen, "frames_ok": frames_ok, "fails": fails,
            "skips": skips, "seconds": elapsed}


def match_frame(f, exp, pending):
    """The four reply checks of sim/protocol_tb.cpp's Step::RX case: length,
    every fixed byte, the CRC recomputed over the decoded frame, and LEN
    against the decoded length."""
    if len(f.dec) != len(exp):
        return False, (f"reply is {len(f.dec)} decoded bytes, the transcript says "
                       f"{len(exp)} ({hexs(f.dec)})")
    for i, e in enumerate(exp):
        if e < 0:
            continue
        if f.dec[i] != e:
            return False, (f"byte {i} is 0x{f.dec[i]:02x}, the transcript says "
                           f"0x{e:02x} ({f.describe()})")
    if not f.crc_ok:
        return False, f"the reply's CRC is 0x{f.crc:04x}, the bytes give 0x{crc16(f.dec[:-2]):04x}"
    if not f.len_ok:
        return False, f"LEN is {f.len} and the frame carries {len(f.dec) - 6} payload bytes"
    return True, ""


# ------------------------------------------------------------------ silicon

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for block in iter(lambda: fh.read(1 << 16), b""):
            h.update(block)
    return h.hexdigest()


def parse_detect_log(path):
    """`openFPGALoader -b icepi-zero --detect` as the f7-silicon target tees
    it: an indented `key value` line per JTAG chain field."""
    out = {"idcode": None, "manufacturer": None, "family": None,
           "model": None, "irlength": None}
    with open(path) as fh:
        for line in fh:
            t = line.split()
            if len(t) >= 2 and t[0] in out and out[t[0]] is None:
                out[t[0]] = t[1]
    return out


def expect_status(dev, st, where, state, loaded, nbytes, image_hash):
    """A STATUS_REP against the state PROTOCOL.md section 7 requires here."""
    if st is None:
        return dev.check(False, f"STATUS_REP {where}: no decoded reply")
    ok = dev.check(st["state"] == state, f"STATUS_REP {where} state",
                   f"{st['state']} {st['state_name']}", state)
    ok &= dev.check(st["model_loaded"] == loaded, f"STATUS_REP {where} model loaded",
                    st["model_loaded"], loaded)
    ok &= dev.check(st["bytes_received"] == nbytes, f"STATUS_REP {where} bytes received",
                    st["bytes_received"], nbytes)
    ok &= dev.check(st["image_hash"] == image_hash, f"STATUS_REP {where} image hash",
                    st["image_hash"], image_hash)
    ok &= dev.check(st["token_index"] == 0, f"STATUS_REP {where} token index",
                    st["token_index"], 0)
    ok &= dev.check(st["run_id"] == 0, f"STATUS_REP {where} run_id", st["run_id"], 0)
    ok &= dev.check(st["outcome"] == 0, f"STATUS_REP {where} outcome",
                    f"{st['outcome']} {st['outcome_name']}", 0)
    return bool(ok)


def silicon_summary(res, dev):
    """The one line `make f7-silicon` publishes."""
    fields, failing = res
    if failing or dev.failures:
        names = failing if failing else ["checks"]
        return f"F7_SILICON=FAIL failing={','.join(names)}"
    return "F7_SILICON=PASS " + " ".join(f"{k}={v}" for k, v in fields)


def cmd_silicon(args, dev, log):
    """The whole F7 sequence against a board that has just been configured.

    PASS requires: the detect log and the bitstream are the pinned board and
    the pinned image; every HELLO_ACK field equals the pinned identity; each
    of the three STATUS_REPs is the state PROTOCOL.md requires at that point;
    the model image loads in the pinned number of chunks and the device's own
    hash over it equals the pinned one; all nine drivable engine vectors pass;
    the 125-case transcript replays with every frame matching; each vector
    whose (op, width, a, b) coincides with a `run` record of that transcript
    reports exactly the cycle count the F6 gate pins for its width; and every
    terminal response arrives inside PROTOCOL.md section 12's timeout.

    Returns (fields, failing); `silicon_summary` turns that into the line.
    """
    fields = []
    failing = []

    def stage(name, mark):
        """True when no check has failed since `mark`."""
        if len(dev.failures) != mark:
            if name not in failing:
                failing.append(name)
            return False
        return True

    # --- the board, and the image it was configured with -------------------
    mark = len(dev.failures)
    det = parse_detect_log(args.detect_log)
    print(f"detect ({args.detect_log}): idcode {det['idcode']} "
          f"{det['manufacturer']} {det['family']} {det['model']} "
          f"irlength {det['irlength']}")
    dev.check(det["idcode"] == PINNED_IDCODE, "detect idcode",
              det["idcode"], PINNED_IDCODE)
    dev.check(det["model"] == PINNED_DEVICE, "detect model",
              det["model"], PINNED_DEVICE)
    stage("device", mark)

    mark = len(dev.failures)
    bit = sha256_file(args.bitstream)
    print(f"bitstream {args.bitstream}: sha256 {bit}")
    dev.check(bit == PINNED_BITSTREAM, "bitstream sha256", bit, PINNED_BITSTREAM)
    stage("bitstream", mark)

    fields.append(("device", det["model"] or "?"))
    fields.append(("bitstream", bit[:8]))
    fields.append(("tool", sha256_file(os.path.abspath(__file__))[:12]))

    # --- HELLO, first contact after configuration --------------------------
    mark = len(dev.failures)
    print("\n--- HELLO, first contact after configuration ---")
    rep, dt = dev.hello()
    print(f"HELLO -> reply in {dt * 1000:.2f} ms")
    report_hello(dev, rep)
    stage("hello", mark)
    fields.append(("hello_ms", f"{dt * 1000:.2f}"))

    # --- STATUS, the power-on state ----------------------------------------
    mark = len(dev.failures)
    print("\n--- STATUS, after configuration ---")
    expect_status(dev, cmd_status(args, dev, log), "after configuration",
                  0, 0, 0, ZERO_HASH)
    stage("status_idle", mark)

    # --- the model image over the wire -------------------------------------
    mark = len(dev.failures)
    print("\n--- the model image over the wire ---")
    ld = cmd_load(argparse.Namespace(image=args.image, chunk=MAX_CHUNK_DATA), dev, log)
    if ld is None:
        failing.append("load")
        return fields, failing
    dev.check(ld["chunks"] == PINNED_CHUNKS, "chunk count", ld["chunks"], PINNED_CHUNKS)
    stage("load", mark)
    fields.append(("chunks", ld["chunks"]))
    fields.append(("load_s", f"{ld['seconds']:.3f}"))

    # --- STATUS, after the load --------------------------------------------
    mark = len(dev.failures)
    print("\n--- STATUS, after the load ---")
    expect_status(dev, cmd_status(args, dev, log), "after the load",
                  2, 1, EXPECT["image_bytes"], EXPECT["image_sha256"])
    stage("status_ready", mark)

    # --- the engine vectors -------------------------------------------------
    mark = len(dev.failures)
    print("\n--- the engine vectors over RUN ---")
    rows = cmd_vectors(argparse.Namespace(file=args.vectors), dev, log)
    if rows is None:
        failing.append("vectors")
        return fields, failing
    _, _, kinds = parse_engine_vectors(args.vectors)
    total = sum(kinds.values())
    passed = sum(1 for x in rows if x["ok"])
    dev.check(total == PINNED_VECTORS_TOTAL, "vector file size",
              total, PINNED_VECTORS_TOTAL)
    dev.check(len(rows) == PINNED_VECTORS_DRIVABLE, "drivable vectors",
              len(rows), PINNED_VECTORS_DRIVABLE)
    dev.check(passed == len(rows), "vectors passing", passed, len(rows))
    stage("vectors", mark)
    fields.append(("vectors", f"{passed}/{len(rows)}"))
    fields.append(("skipped", total - len(rows)))

    # --- the transcript, frame for frame ------------------------------------
    mark = len(dev.failures)
    print("\n--- the protocol transcript, frame for frame ---")
    rp = cmd_replay(argparse.Namespace(file=args.transcript,
                                       silence_ms=args.silence_ms), dev, log)
    if rp is None:
        failing.append("replay")
        return fields, failing
    cases = rp["pass"] + rp["fail"] + rp["skipped"]
    dev.check(cases == PINNED_REPLAY_CASES, "transcript cases",
              cases, PINNED_REPLAY_CASES)
    dev.check(rp["pass"] == PINNED_REPLAY_DRIVEN, "transcript cases replayed",
              rp["pass"], PINNED_REPLAY_DRIVEN)
    dev.check(rp["fail"] == 0, "transcript cases failing", rp["fail"], 0)
    dev.check(rp["frames"] == PINNED_REPLAY_FRAMES, "transcript frames",
              rp["frames"], PINNED_REPLAY_FRAMES)
    dev.check(rp["frames_ok"] == PINNED_REPLAY_FRAMES, "transcript frames matching",
              rp["frames_ok"], PINNED_REPLAY_FRAMES)
    stage("replay", mark)
    fields.append(("replay", f"{rp['pass']}/{cases}"))
    fields.append(("frames", f"{rp['frames_ok']}/{rp['frames']}"))

    # --- the cycle counts the F6 gate pins ----------------------------------
    # A vector and a transcript run record coincide when their op code, width
    # and both operands are the same; the transcript's own cycles_min and
    # cycles_max bound the count and the gate's span fixes it exactly.
    mark = len(dev.failures)
    print("\n--- device cycles against the F6 gate's pinned spans ---")
    recs = {}
    for c in parse_protocol_vectors(args.transcript)[1]:
        for kind, arg in c.steps:
            if kind == "run":
                recs.setdefault((arg["op"], arg["width"], arg["a"], arg["b"]), arg)
    observed = {}
    for x in rows:
        res = x["r"]["result"]
        if res is None:
            continue
        v = x["v"]
        rec = recs.get((x["op"], v["width"], v["a"], v["b"]))
        if rec is None:
            print(f"    {v['name']:<18} cycles={res['cycles']:>12}  no transcript "
                  f"run record with these operands; bounded, not pinned")
            continue
        pin = PINNED_RUN_CYCLES.get(v["width"])
        dev.check(pin is not None,
                  f"{v['name']}: no pinned span at width {v['width']}")
        dev.check(res["cycles"] == pin, f"{v['name']} reproduces the pinned span",
                  res["cycles"], pin)
        dev.check(rec["cycles_min"] <= res["cycles"] <= rec["cycles_max"],
                  f"{v['name']} inside the transcript bound", res["cycles"],
                  f"[{rec['cycles_min']}, {rec['cycles_max']}]")
        observed[v["width"]] = res["cycles"]
        print(f"    {v['name']:<18} cycles={res['cycles']:>12}  = {rec['name']}, "
              f"pinned {pin}, bound [{rec['cycles_min']}, {rec['cycles_max']}]")
    for w in sorted(PINNED_RUN_CYCLES):
        dev.check(w in observed,
                  f"a vector coinciding with a transcript run at width {w}")
    stage("cycles", mark)
    for w in sorted(PINNED_RUN_CYCLES):
        fields.append((f"cycles_w{w}", observed.get(w, "-")))

    # --- PROTOCOL.md section 12 on the wire ---------------------------------
    mark = len(dev.failures)
    margins = [(100.0 * (1.0 - x["r"]["total_ms"] /
                         (run_terminal_timeout(x["v"]["width"]) * 1000.0)),
                x["v"]["name"], x["r"]["total_ms"],
                run_terminal_timeout(x["v"]["width"]) * 1000.0)
               for x in rows if x["r"]["total_ms"] is not None]
    dev.check(bool(margins), "at least one vector produced a terminal response")
    worst = min(margins) if margins else (0.0, "-", 0.0, 0.0)
    print(f"\n  tightest section 12 margin: {worst[0]:.1f}% of the budget left at "
          f"{worst[1]} ({worst[2]:.1f} ms of {worst[3]:.0f} ms)")
    dev.check(worst[0] > 0.0, "every terminal response inside its section 12 timeout",
              f"{worst[0]:.1f}% left at {worst[1]}", "> 0%")
    stage("timeout_margin", mark)
    fields.append(("timeout_margin_min", f"{worst[0]:.1f}%"))

    # --- STATUS, RESET, HELLO ------------------------------------------------
    mark = len(dev.failures)
    print("\n--- STATUS, after the transcript ---")
    expect_status(dev, cmd_status(args, dev, log), "after the transcript",
                  0, 0, 0, ZERO_HASH)
    stage("status_final", mark)

    mark = len(dev.failures)
    print("\n--- RESET ---")
    cmd_reset(args, dev, log)
    stage("reset", mark)

    mark = len(dev.failures)
    print("\n--- HELLO, after the RESET ---")
    rep, dt = dev.hello()
    print(f"HELLO -> reply in {dt * 1000:.2f} ms")
    report_hello(dev, rep)
    stage("hello_after_reset", mark)

    return fields, failing


def wait_for_port(path, settle):
    """After openFPGALoader hands the FT231X back, the serial node can take a
    moment to reappear.  Waits for it, then lets the device settle."""
    if settle <= 0:
        return
    deadline = time.monotonic() + max(settle, 5.0)
    while not os.path.exists(path) and time.monotonic() < deadline:
        time.sleep(0.1)
    time.sleep(settle)


# ------------------------------------------------------------------- main

def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    ap = argparse.ArgumentParser(
        prog="protocol_host.py",
        description="host for the Int-BitGPT serial protocol (PROTOCOL.md 1.0)")
    ap.add_argument("--port", default=None,
                    help="the serial port; macOS /dev/cu.usbserial-*, Linux /dev/ttyUSB*")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--out", default="build/development/f7",
                    help="directory for the wire transcript")
    ap.add_argument("--tag", default=None, help="suffix for the transcript file name")
    ap.add_argument("--settle", type=float, default=0.0,
                    help="seconds to wait for the serial node and the device "
                         "before the first frame; f7-silicon passes 2, because "
                         "openFPGALoader has just had the FT231X in bit-bang mode")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("selftest", help="CRC and SLIP known answers; opens no port")
    sub.add_parser("hello", help="HELLO, and check HELLO_ACK against the pinned identity")
    sub.add_parser("status", help="STATUS")
    sub.add_parser("reset", help="RESET")

    p = sub.add_parser("load", help="MODEL_BEGIN / MODEL_CHUNK* / MODEL_END")
    p.add_argument("image")
    p.add_argument("--chunk", type=int, default=MAX_CHUNK_DATA)

    p = sub.add_parser("run", help="one RUN")
    p.add_argument("--op", required=True, choices=sorted(OP_CODES))
    p.add_argument("--width", required=True, type=int)
    p.add_argument("--a", required=True)
    p.add_argument("--b", required=True)
    p.add_argument("--run-id", type=lambda s: int(s, 0), default=0)

    p = sub.add_parser("vectors", help="the run records of engine_vectors.txt over RUN")
    p.add_argument("file")

    p = sub.add_parser("replay", help="a protocol_vectors.txt transcript")
    p.add_argument("file")
    p.add_argument("--silence-ms", type=float, default=60.0,
                   help="floor for a transcript silence window, in ms "
                        "(the FT231X latency timer defaults to 16 ms)")

    p = sub.add_parser("silicon",
                       help="the whole F7 sequence on a board that has just "
                            "been configured, and one F7_SILICON line")
    p.add_argument("--detect-log", required=True,
                   help="the `openFPGALoader -b icepi-zero --detect` output "
                        "the f7-silicon target tees before the load")
    p.add_argument("--bitstream", required=True,
                   help="the bitstream file that was loaded, for its sha256")
    p.add_argument("--image", required=True, help="the packed model image")
    p.add_argument("--vectors", required=True, help="an engine_vectors.txt")
    p.add_argument("--transcript", required=True, help="a protocol_vectors.txt")
    p.add_argument("--silence-ms", type=float, default=60.0,
                   help="floor for a transcript silence window, in ms "
                        "(the FT231X latency timer defaults to 16 ms)")

    args = ap.parse_args(argv)

    os.makedirs(args.out, exist_ok=True)
    tag = args.tag or time.strftime("%Y%m%dT%H%M%S")
    path = os.path.join(args.out, f"wire-{args.cmd}-{tag}.log")
    log = Transcript(path, ["protocol_host.py"] + argv)

    rc = 0
    try:
        if args.cmd == "selftest":
            rc = cmd_selftest(args, log)
        else:
            if not args.port:
                print("pass --port; macOS /dev/cu.usbserial-*, Linux /dev/ttyUSB*",
                      file=sys.stderr)
                log.note("no --port given")
                return 2
            wait_for_port(args.port, args.settle)
            link = Link(args.port, args.baud, log)
            time.sleep(0.2)
            link.flush_input()
            dev = Device(link, log)
            silicon = None
            try:
                if args.cmd == "hello":
                    cmd_hello(args, dev, log)
                elif args.cmd == "status":
                    cmd_status(args, dev, log)
                elif args.cmd == "reset":
                    cmd_reset(args, dev, log)
                elif args.cmd == "load":
                    cmd_load(args, dev, log)
                elif args.cmd == "run":
                    cmd_run(args, dev, log)
                elif args.cmd == "vectors":
                    cmd_vectors(args, dev, log)
                elif args.cmd == "replay":
                    cmd_replay(args, dev, log)
                elif args.cmd == "silicon":
                    silicon = cmd_silicon(args, dev, log)
            finally:
                link.close()
            print(f"\nchecks={dev.checks} failures={len(dev.failures)}")
            for f in dev.failures[:20]:
                print(f"  - {f}")
            rc = 0 if not dev.failures else 1
            if args.cmd == "silicon":
                if silicon is None:
                    silicon = ([], ["aborted"])
                print("\n" + silicon_summary(silicon, dev))
                if silicon[1]:
                    rc = 1
    finally:
        log.note(f"exit code {rc}")
        log.close()
        print(f"transcript: {path}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
