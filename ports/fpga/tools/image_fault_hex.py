#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Write a $readmemh image with exactly one byte corrupted, for the hardware
fault-injection test of bitgpt_sha256_icepi_top.

The pristine image must match image_identity.json (fail closed).  One byte at
<offset> is XORed with <xor> (non-zero), the corrupted image goes to <out.hex>
one byte per line, and <out.json> records the corrupted image's SHA-256 with
the verdict line the board must print, judged by icepi_uart_check.py --expect:

  offset 12..15   declared-length field  -> F 8  err_image_length (the device
                  receives 27,312 bytes; the corrupted field declares otherwise)
  offset 96..103  fingerprint field      -> F 2  err_fingerprint
  anything else   header or body byte    -> F 1  err_image_hash

err_image_identity (flag 4) is unreachable in this test design: the host digest
is the device's own pinned constant and the received length is always the full
image.  Work item T3.2 covers it in simulation.
"""
import hashlib
import json
import sys


def expected_flags(offset):
    if 12 <= offset <= 15:
        return "8", "err_image_length"
    if 96 <= offset <= 103:
        return "2", "err_fingerprint"
    return "1", "err_image_hash"


def main(argv):
    if len(argv) != 7:
        sys.exit("usage: image_fault_hex.py <model_image.bin> <image_identity.json> "
                 "<offset> <xor> <out.hex> <out.json>")
    data = bytearray(open(argv[1], "rb").read())
    identity = json.load(open(argv[2]))
    offset, xor = int(argv[3], 0), int(argv[4], 0)
    if len(data) != identity["image_bytes"]:
        sys.exit(f"image is {len(data)} bytes, identity pins {identity['image_bytes']}")
    if hashlib.sha256(data).hexdigest() != identity["image_sha256"]:
        sys.exit("pristine image sha256 is not the pinned one; refusing to corrupt it")
    if not 0 <= offset < len(data):
        sys.exit(f"offset {offset} outside the {len(data)}-byte image")
    if not 1 <= xor <= 255:
        sys.exit("xor must be 1..255 so exactly one byte changes")
    data[offset] ^= xor
    digest = hashlib.sha256(bytes(data)).hexdigest()
    flags, reason = expected_flags(offset)
    with open(argv[5], "w") as out:
        out.write("".join(f"{b:02x}\n" for b in data))
    record = {"pristine_sha256": identity["image_sha256"], "offset": offset, "xor": xor,
              "image_bytes": len(data), "image_sha256": digest,
              "expected_verdict": "F", "expected_flags": flags, "reason": reason}
    with open(argv[6], "w") as out:
        json.dump(record, out, indent=2)
        out.write("\n")
    print(f"IMAGE_FAULT_HEX=OK offset={offset} xor={xor:#x} sha256={digest} "
          f"expect=F{flags} reason={reason} out={argv[5]}")


if __name__ == "__main__":
    main(sys.argv)
