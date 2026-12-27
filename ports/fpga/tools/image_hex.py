#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Write the packed model image as a $readmemh file, one byte per line.

Fails closed: the image must have image_identity.json's length and SHA-256,
so a ROM can only ever be initialised with the tracked image.
"""
import hashlib
import json
import sys


def main(argv):
    if len(argv) != 4:
        sys.exit("usage: image_hex.py <model_image.bin> <image_identity.json> <out.hex>")
    data = open(argv[1], "rb").read()
    identity = json.load(open(argv[2]))
    digest = hashlib.sha256(data).hexdigest()
    if len(data) != identity["image_bytes"]:
        sys.exit(f"image is {len(data)} bytes, identity pins {identity['image_bytes']}")
    if digest != identity["image_sha256"]:
        sys.exit(f"image sha256 {digest} is not the pinned {identity['image_sha256']}")
    with open(argv[3], "w") as out:
        out.write("".join(f"{b:02x}\n" for b in data))
    print(f"IMAGE_HEX=OK bytes={len(data)} sha256={digest} out={argv[3]}")


if __name__ == "__main__":
    main(sys.argv)
