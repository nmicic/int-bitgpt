#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""check_image.py — independent validator for the F1 model image.

Deliberately shares no code with pack_model.c: every constant below is
transcribed from IMAGE.md (the spec), not from the packer, and the model's
ground truth enters only through models/manifest.json and a fresh SHA-256 of
the pinned model header. The one thing taken from the packed artifacts is the
pair of canonical byte files, and those are compared byte-for-byte against a
reconstruction decoded out of the image itself — that comparison IS the
round-trip test.

The last check is the binding one, and it is the reason the others are not
enough. Structural validation, the ternary decode, and the FNV-1a-64
recompute together establish that the image is *a* well-formed encoding of
*a* model whose 18 mutable tables hash correctly. They do not establish that
it is THE canonical image: the 13 beta scales sit outside the fingerprint
domain by the pinned source's own design (bitgpt_verify.c:179-183) while each
scales a whole BitLinear output, and FNV-1a-64 resists accident, not intent.
So the image, and both canonical files, are finally compared against
../image_identity.json — a tracked, reviewed pin, never a build output. A
missing or self-inconsistent pin is a failure, not a skipped check.

Usage:
    check_image.py <dir>             validate <dir>/{model_image.bin,
                                     canonical.bin,canonical_betas.bin}
    check_image.py <dir> --battery   also run the malformed-image battery

Exit 0 with PASS lines on success; exit 1 with IMAGE_CHECK=FAIL error=E_*
naming the first failed check otherwise. Stdlib only.
"""

import hashlib
import json
import sys
from pathlib import Path

# ---- spec constants (normative copy: ports/fpga/IMAGE.md) -------------------

MAGIC = b"IBGPTIMG"
VERSION = 1
HEADER_BYTES = 448
IMAGE_BYTES = 27312
SECTION_COUNT = 19
MODEL_ID = b"int-bitgpt-alu-d32-relu-s1337-v1"
GEOMETRY = (32, 3, 2, 6, 17, 5, 4, 5)  # d, L, H, W, vocab, nsig, sig_mod, nops
EXPECTED_FINGERPRINT = 0x85A1925897161E9B
FNV_BASIS = 1469598103934665603  # bitgpt_verify.c's pinned offset basis
FNV_PRIME = 1099511628211
ENC_TERNARY = 0x01
ENC_Q16_48_LE = 0x02
CANONICAL_BYTES = 54816
BETA_COUNT = 13

# (name, per_layer, is_ternary, values_per_layer) in fingerprint order
TENSOR_SPEC = [
    ("qkv_w", True, True, 3072), ("proj_w", True, True, 1024),
    ("fc1_w", True, True, 4096), ("fc2_w", True, True, 4096),
    ("head_w", False, True, 544), ("tok_emb", False, False, 544),
    ("sig_emb", False, False, 160), ("seg_emb", False, False, 160),
    ("lnf_w", False, False, 32), ("lnf_b", False, False, 32),
    ("ln1_w", True, False, 32), ("ln1_b", True, False, 32),
    ("ln2_w", True, False, 32), ("ln2_b", True, False, 32),
    ("qkv_b", True, False, 96), ("proj_b", True, False, 32),
    ("fc1_b", True, False, 128), ("fc2_b", True, False, 32),
]
N_LAYERS = 3

TERNARY_DECODE = {0: 0, 1: 1, 2: -1}  # code 3 is invalid by construction


def expected_sections():
    """Derive the full 19-entry section table from the spec alone."""
    out = []
    off = HEADER_BYTES
    for name, per_layer, is_tern, n in TENSOR_SPEC:
        layers = N_LAYERS if per_layer else 1
        count = n * layers
        length = count // 4 if is_tern else count * 8
        enc = ENC_TERNARY if is_tern else ENC_Q16_48_LE
        out.append((name, off, length, count, enc, layers))
        off += length
    out.append(("betas", off, BETA_COUNT * 8, BETA_COUNT, ENC_Q16_48_LE, 1))
    off += BETA_COUNT * 8
    assert off == IMAGE_BYTES, "spec arithmetic broken"
    return out


class CheckError(Exception):
    def __init__(self, code, detail):
        super().__init__(f"{code}: {detail}")
        self.code = code
        self.detail = detail


def u16(b, o):
    return int.from_bytes(b[o:o + 2], "big")


def u32(b, o):
    return int.from_bytes(b[o:o + 4], "big")


def fnv1a64(data):
    h = FNV_BASIS
    for byte in data:
        h ^= byte
        h = (h * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


IDENTITY_KEYS = ("model_id", "format_version", "header_bytes", "image_bytes",
                 "image_sha256", "payload_sha256", "fingerprint", "section_count",
                 "canonical_bytes", "canonical_sha256",
                 "canonical_betas_bytes", "canonical_betas_sha256")


def validate_identity(ident):
    """The pin must be complete, well-formed, and agree with this checker's own
    spec constants — so a tampered pin cannot bless a differently shaped image
    without also editing the constants at the top of this file."""
    missing = [k for k in IDENTITY_KEYS if k not in ident]
    if missing:
        raise CheckError("E_IDENTITY_FILE", f"missing keys: {', '.join(missing)}")
    for key, width in (("image_sha256", 64), ("payload_sha256", 64),
                       ("canonical_sha256", 64), ("canonical_betas_sha256", 64),
                       ("fingerprint", 16)):
        v = ident[key]
        if not isinstance(v, str) or len(v) != width or any(c not in "0123456789abcdef" for c in v):
            raise CheckError("E_IDENTITY_FILE", f"{key} is not {width} lowercase hex digits")
    expected = {
        "model_id": MODEL_ID.decode(), "format_version": VERSION,
        "header_bytes": HEADER_BYTES, "image_bytes": IMAGE_BYTES,
        "fingerprint": f"{EXPECTED_FINGERPRINT:016x}", "section_count": SECTION_COUNT,
        "canonical_bytes": CANONICAL_BYTES, "canonical_betas_bytes": BETA_COUNT * 8,
    }
    for key, want in expected.items():
        if ident[key] != want:
            raise CheckError("E_IDENTITY_FILE",
                             f"pinned {key} is {ident[key]!r}, this checker's spec says {want!r}")


def validate_publication(spec_text, ident):
    """Require IMAGE.md's identity table to publish each pinned field in its
    named row.  A bare substring search is insufficient: the right digest in
    an unrelated comment must not bless a stale or falsified table row."""
    rows = {}
    for line in spec_text.splitlines():
        line = line.strip()
        if not (line.startswith("|") and line.endswith("|")):
            continue
        cells = [cell.strip() for cell in line[1:-1].split("|")]
        if len(cells) == 2:
            rows[cells[0]] = cells[1]

    payload_bytes = ident["image_bytes"] - ident["header_bytes"]
    expected = {
        "image length":
            f"**{ident['image_bytes']:,} bytes** ({ident['header_bytes']:,}-byte header + "
            f"{payload_bytes:,}-byte payload)",
        "image SHA-256": f"`{ident['image_sha256']}`",
        "payload SHA-256": f"`{ident['payload_sha256']}`",
        "model fingerprint":
            f"`{ident['fingerprint']}` (FNV-1a-64, `src/bitgpt_verify.c` domain)",
        "canonical stream":
            f"{ident['canonical_bytes']:,} bytes, SHA-256 `{ident['canonical_sha256']}`; "
            "its FNV-1a-64 is the fingerprint above",
        "canonical betas":
            f"{ident['canonical_betas_bytes']:,} bytes, SHA-256 "
            f"`{ident['canonical_betas_sha256']}`",
    }
    for label, want in expected.items():
        got = rows.get(label)
        if got != want:
            raise CheckError("E_IDENTITY_FILE",
                             f"{label!r} row in IMAGE.md is {got!r}, expected {want!r}")


def check(image, canonical_file, betas_file, manifest, model_bytes, identity):
    """Run every image check in order; raise CheckError at the first failure."""
    # 0. the pin must be usable before anything is measured against it
    validate_identity(identity)
    # 1. sizes: actual length against the spec, then the declared field
    #    against both (a lying image_bytes field is a size error, not a
    #    header nit — MODEL_END check 2 compares it against the device pin)
    if len(image) != IMAGE_BYTES:
        raise CheckError("E_SIZE", f"file is {len(image)} bytes, spec says {IMAGE_BYTES}")
    # 2. fixed header scalars
    if image[0:8] != MAGIC:
        raise CheckError("E_MAGIC", f"magic {image[0:8]!r}")
    if u16(image, 8) != VERSION:
        raise CheckError("E_VERSION", f"version {u16(image, 8)}")
    if u16(image, 10) != HEADER_BYTES:
        raise CheckError("E_HEADER_BYTES", f"header_bytes {u16(image, 10)}")
    if u32(image, 12) != IMAGE_BYTES:
        raise CheckError("E_SIZE", f"image_bytes field {u32(image, 12)} != actual {len(image)}")
    # 3. identity: the id in the image, the id in the manifest, the spec's id
    if image[16:48] != MODEL_ID:
        raise CheckError("E_MODEL_ID", f"model_id {image[16:48]!r}")
    if manifest["model_id"].encode() != MODEL_ID:
        raise CheckError("E_MODEL_ID", "manifest model_id differs from spec")
    # 4. geometry
    geom = tuple(u16(image, 48 + 2 * i) for i in range(8))
    if geom != GEOMETRY:
        raise CheckError("E_GEOMETRY", f"geometry {geom}")
    # 5. artifact hash: header field == manifest == fresh hash of the header file
    artifact_field = image[64:96].hex()
    artifact_fresh = hashlib.sha256(model_bytes).hexdigest()
    if artifact_field != manifest["artifact_sha256"]:
        raise CheckError("E_ARTIFACT_HASH", "header field differs from manifest")
    if artifact_fresh != manifest["artifact_sha256"]:
        raise CheckError("E_ARTIFACT_HASH", "model header file hash differs from manifest")
    # 6. fingerprint field (what MODEL_END check 3 reads)
    fp_field = int.from_bytes(image[96:104], "big")
    if fp_field != EXPECTED_FINGERPRINT:
        raise CheckError("E_FINGERPRINT_FIELD", f"field {fp_field:016x}")
    # 7. payload digest (what MODEL_END checks 4 and 5 compare)
    payload = image[HEADER_BYTES:]
    if hashlib.sha256(payload).digest() != image[104:136]:
        raise CheckError("E_PAYLOAD_HASH", "payload sha256 differs from header field")
    # 8. section table: count, reserved bytes, then every entry against the
    #    spec-derived table — offsets contiguous from 448, 8-aligned, closing
    #    exactly at 27,312
    if u16(image, 136) != SECTION_COUNT:
        raise CheckError("E_SECTION_TABLE", f"section_count {u16(image, 136)}")
    if image[138:144] != b"\x00" * 6:
        raise CheckError("E_SECTION_TABLE", "header reserved bytes nonzero")
    table = []
    for s, (name, e_off, e_len, e_cnt, e_enc, e_lay) in enumerate(expected_sections()):
        base = 144 + 16 * s
        off, length, count = u32(image, base), u32(image, base + 4), u32(image, base + 8)
        enc, layers = image[base + 12], image[base + 13]
        if image[base + 14:base + 16] != b"\x00\x00":
            raise CheckError("E_SECTION_TABLE", f"section {s + 1} reserved bytes nonzero")
        if off % 8:
            raise CheckError("E_SECTION_TABLE", f"section {s + 1} offset {off} not 8-aligned")
        if (off, length, count, enc, layers) != (e_off, e_len, e_cnt, e_enc, e_lay):
            raise CheckError(
                "E_SECTION_TABLE",
                f"section {s + 1} ({name}) is {(off, length, count, enc, layers)}, "
                f"spec says {(e_off, e_len, e_cnt, e_enc, e_lay)}")
        table.append((name, off, length, count, enc, layers))
    if table[-1][1] + table[-1][2] != IMAGE_BYTES:
        raise CheckError("E_SECTION_TABLE", "last section does not close the image")
    # 9. ternary scan: every 2-bit code in every ternary section must decode;
    #    code 3 is the reject value. Runs before the fingerprint recompute so
    #    an invalid weight is named as such, not as a hash mismatch.
    for name, off, length, count, enc, layers in table:
        if enc != ENC_TERNARY:
            continue
        if length * 4 != count:
            raise CheckError("E_SECTION_TABLE", f"{name}: {count} values in {length} bytes")
        for i, byte in enumerate(image[off:off + length]):
            for pair in range(4):
                if (byte >> (2 * pair)) & 3 == 3:
                    raise CheckError(
                        "E_TERNARY_CODE",
                        f"{name}: invalid code 11 at byte {i}, pair {pair}")
    # 10. canonical reconstruction and fingerprint recompute: decode sections
    #     1–18 back to the fingerprint's byte domain (ternary as two's-
    #     complement int8, Q16.48 kept little-endian) and demand the pinned
    #     FNV-1a-64 comes out
    canonical = bytearray()
    for name, off, length, count, enc, layers in table[:-1]:
        if enc == ENC_TERNARY:
            vals = []
            for byte in image[off:off + length]:
                for pair in range(4):
                    vals.append(TERNARY_DECODE[(byte >> (2 * pair)) & 3])
            canonical.extend((v & 0xFF) for v in vals)
        else:
            canonical.extend(image[off:off + length])
    if len(canonical) != CANONICAL_BYTES:
        raise CheckError("E_FINGERPRINT_RECOMPUTE",
                         f"canonical stream is {len(canonical)} bytes")
    fp = fnv1a64(canonical)
    if fp != EXPECTED_FINGERPRINT:
        raise CheckError("E_FINGERPRINT_RECOMPUTE",
                         f"decoded fingerprint {fp:016x} != {EXPECTED_FINGERPRINT:016x}")
    # 11. round trip against the packer's canonical files
    if bytes(canonical) != canonical_file:
        raise CheckError("E_CANONICAL_MISMATCH",
                         "decoded canonical stream differs from canonical.bin")
    betas_off, betas_len = table[-1][1], table[-1][2]
    if image[betas_off:betas_off + betas_len] != betas_file:
        raise CheckError("E_BETAS_MISMATCH",
                         "beta section differs from canonical_betas.bin")
    # 12. the binding: every published artifact against the tracked pin. Last,
    #     like PROTOCOL.md's MODEL_END check 5, so the specific diagnostics
    #     above name a likely cause before the opaque digest comparison does.
    #     Passing 1 through 11 while failing this is possible — a coordinated
    #     beta mutation does exactly that — and must still be rejected.
    for what, blob, key in (("image", image, "image_sha256"),
                            ("payload", image[HEADER_BYTES:], "payload_sha256"),
                            ("canonical.bin", canonical_file, "canonical_sha256"),
                            ("canonical_betas.bin", betas_file, "canonical_betas_sha256")):
        got = hashlib.sha256(blob).hexdigest()
        if got != identity[key]:
            raise CheckError("E_IMAGE_IDENTITY",
                             f"{what} sha256 is {got}, pinned {identity[key]}")
    return fp


# ---- malformed-image battery ------------------------------------------------

def patch_payload_hash(img):
    """Re-seal a mutated payload so checks past #7 become reachable."""
    img[104:136] = hashlib.sha256(bytes(img[HEADER_BYTES:])).digest()
    return img


def battery_cases():
    """(name, mutate(image, canonical, betas, identity) -> same four, expected_code)"""
    secs = expected_sections()
    tok_emb_off = next(off for name, off, *_ in secs if name == "tok_emb")
    betas_off = secs[-1][1]

    def m(fn):
        """Mutate the artifacts, leaving the tracked pin alone."""
        def apply(img, can, bet, ident):
            return (*fn(bytearray(img), bytearray(can), bytearray(bet)), ident)
        return apply

    def mi(fn):
        """Mutate the tracked pin, leaving the artifacts alone."""
        def apply(img, can, bet, ident):
            return img, can, bet, fn(dict(ident))
        return apply

    return [
        ("truncated", m(lambda i, c, b: (i[:-100], c, b)), "E_SIZE"),
        ("bad_magic", m(lambda i, c, b: (i[:0] + b"X" + i[1:], c, b)), "E_MAGIC"),
        ("bad_version", m(lambda i, c, b: (i[:8] + (2).to_bytes(2, "big") + i[10:], c, b)), "E_VERSION"),
        ("bad_header_bytes", m(lambda i, c, b: (i[:10] + (456).to_bytes(2, "big") + i[12:], c, b)), "E_HEADER_BYTES"),
        ("image_bytes_oversize", m(lambda i, c, b: (i[:12] + (IMAGE_BYTES + 16).to_bytes(4, "big") + i[16:], c, b)), "E_SIZE"),
        ("wrong_model_id", m(lambda i, c, b: (i[:16] + b"X" + i[17:], c, b)), "E_MODEL_ID"),
        ("wrong_geometry", m(lambda i, c, b: (i[:48] + (33).to_bytes(2, "big") + i[50:], c, b)), "E_GEOMETRY"),
        ("artifact_tamper", m(lambda i, c, b: (i[:64] + bytes([i[64] ^ 1]) + i[65:], c, b)), "E_ARTIFACT_HASH"),
        ("fingerprint_tamper", m(lambda i, c, b: (i[:96] + bytes([i[96] ^ 1]) + i[97:], c, b)), "E_FINGERPRINT_FIELD"),
        ("payload_tamper", m(lambda i, c, b: (i[:HEADER_BYTES] + bytes([i[HEADER_BYTES] ^ 1]) + i[HEADER_BYTES + 1:], c, b)), "E_PAYLOAD_HASH"),
        ("section_misordered", m(lambda i, c, b: (i[:144 + 16] + (u32(i, 144 + 16) + 8).to_bytes(4, "big") + i[144 + 16 + 4:], c, b)), "E_SECTION_TABLE"),
        # the next two re-seal the payload hash so the deeper check is what fires
        ("ternary_invalid_resealed", m(lambda i, c, b: (patch_payload_hash(i[:HEADER_BYTES] + b"\xff" + i[HEADER_BYTES + 1:]), c, b)), "E_TERNARY_CODE"),
        ("fixed_tamper_resealed", m(lambda i, c, b: (patch_payload_hash(i[:tok_emb_off] + bytes([i[tok_emb_off] ^ 1]) + i[tok_emb_off + 1:]), c, b)), "E_FINGERPRINT_RECOMPUTE"),
        ("canonical_tamper", m(lambda i, c, b: (i, c[:0] + bytes([c[0] ^ 1]) + c[1:], b)), "E_CANONICAL_MISMATCH"),
        ("betas_tamper", m(lambda i, c, b: (i, c, b[:0] + bytes([b[0] ^ 1]) + b[1:])), "E_BETAS_MISMATCH"),
        # The case every other check is blind to, and the reason check 12
        # exists: a beta is outside the fingerprint domain by the pinned
        # source's own design, so altering one in the image AND in
        # canonical_betas.bin AND re-sealing the payload digest satisfies
        # checks 1-11 while changing what the model computes.
        ("beta_coordinated_reseal", m(lambda i, c, b: (
            patch_payload_hash(i[:betas_off] + bytes([i[betas_off] ^ 1]) + i[betas_off + 1:]),
            c, b[:0] + bytes([b[0] ^ 1]) + b[1:])), "E_IMAGE_IDENTITY"),
        # the pin is read, not hard-coded here
        ("identity_pin_tampered", mi(lambda d: {**d, "image_sha256": "00" * 32}), "E_IMAGE_IDENTITY"),
        # ... and cannot bless a differently shaped image on its own
        ("identity_pin_inconsistent", mi(lambda d: {**d, "image_bytes": IMAGE_BYTES + 8}), "E_IDENTITY_FILE"),
    ]


def main():
    args = [a for a in sys.argv[1:] if a != "--battery"]
    run_battery = "--battery" in sys.argv[1:]
    if len(args) != 1:
        print(__doc__, file=sys.stderr)
        return 2
    outdir = Path(args[0])
    repo = Path(__file__).resolve().parents[3]

    image = (outdir / "model_image.bin").read_bytes()
    canonical_file = (outdir / "canonical.bin").read_bytes()
    betas_file = (outdir / "canonical_betas.bin").read_bytes()
    manifest = json.loads((repo / "models" / "manifest.json").read_text())
    model_bytes = (repo / manifest["artifact"]).read_bytes()

    # The pin, and the document that publishes it, must move together: a pin
    # the spec does not quote is a pin nobody reviewed.
    pin_path = Path(__file__).resolve().parents[1] / "image_identity.json"
    spec_path = Path(__file__).resolve().parents[1] / "IMAGE.md"
    try:
        identity = json.loads(pin_path.read_text())
    except (OSError, ValueError) as e:
        print(f"IMAGE_CHECK=FAIL error=E_IDENTITY_FILE {pin_path.name} unusable: {e}")
        return 1
    spec_text = spec_path.read_text()
    try:
        validate_identity(identity)
        validate_publication(spec_text, identity)
    except CheckError as e:
        print(f"IMAGE_CHECK=FAIL error={e.code} {e.detail}")
        return 1

    if len(canonical_file) != CANONICAL_BYTES:
        print(f"IMAGE_CHECK=FAIL error=E_CANONICAL_MISMATCH canonical.bin is "
              f"{len(canonical_file)} bytes, spec says {CANONICAL_BYTES}")
        return 1
    if len(betas_file) != BETA_COUNT * 8:
        print(f"IMAGE_CHECK=FAIL error=E_BETAS_MISMATCH canonical_betas.bin is "
              f"{len(betas_file)} bytes, spec says {BETA_COUNT * 8}")
        return 1

    try:
        fp = check(image, canonical_file, betas_file, manifest, model_bytes, identity)
    except CheckError as e:
        print(f"IMAGE_CHECK=FAIL error={e.code} {e.detail}")
        return 1
    sha = hashlib.sha256(image).hexdigest()
    print(f"image sha256: {sha}")
    print(f"IMAGE_IDENTITY=PASS image, payload, and both canonical files match "
          f"{pin_path.name}, which {spec_path.name} publishes")
    print(f"IMAGE_CHECK=PASS sections={SECTION_COUNT} payload={IMAGE_BYTES - HEADER_BYTES}B "
          f"fingerprint={fp:016x}")

    if not run_battery:
        return 0
    failures = 0
    for name, mutate, want in battery_cases():
        xi, xc, xb, xid = mutate(image, canonical_file, betas_file, identity)
        try:
            check(bytes(xi), bytes(xc), bytes(xb), manifest, model_bytes, xid)
            print(f"BATTERY {name}=FAIL accepted a malformed image")
            failures += 1
        except CheckError as e:
            if e.code == want:
                print(f"BATTERY {name}=PASS rejected={e.code}")
            else:
                print(f"BATTERY {name}=FAIL rejected={e.code}, wanted {want}")
                failures += 1
    publication_cases = 1
    table_row = f"| image SHA-256 | `{identity['image_sha256']}` |"
    falsified_row = f"| image SHA-256 | `{'00' * 32}` |"
    falsified_spec = spec_text.replace(table_row, falsified_row, 1)
    # Reproduce the old check's bypass: leave the correct value elsewhere.
    falsified_spec += f"\n<!-- unrelated: {identity['image_sha256']} -->\n"
    try:
        validate_publication(falsified_spec, identity)
        print("BATTERY identity_publication_field=FAIL accepted a falsified table row")
        failures += 1
    except CheckError as e:
        if e.code == "E_IDENTITY_FILE":
            print("BATTERY identity_publication_field=PASS rejected=E_IDENTITY_FILE")
        else:
            print(f"BATTERY identity_publication_field=FAIL rejected={e.code}, "
                  "wanted E_IDENTITY_FILE")
            failures += 1
    if failures:
        print(f"IMAGE_BATTERY=FAIL failures={failures}")
        return 1
    print(f"IMAGE_BATTERY=PASS cases={len(battery_cases()) + publication_cases}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
