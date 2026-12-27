# IMAGE.md — the F1 packed model image

This document is the normative definition of `model_image.bin`, the byte
stream the host feeds the device through `MODEL_CHUNK` frames and seals with
`MODEL_END`. Three checks are required: a byte-exact round trip to the
canonical stream, stable bytes across clean packs, and identity against the
tracked whole-image digest. Round-trip consistency alone does not establish
that the tensors are the canonical ones. All three checks are enforced by
the tools in `tools/` and wired into `make image-check`. The
image is a pure function of the pinned model arrays and this spec: no
timestamps, no host paths, no compiler-dependent values.

Everything the device pins at build time is in the next section. Everything
else here exists so that a checker written from this document alone, sharing
no code with the packer, accepts the packer's output and rejects every
malformed variant — which is exactly what `tools/check_image.py` is.

## Published constants

Measured from `make image` at F1 and pinned thereafter; a device build takes
these two values and the fingerprint as its three constants, and
`PROTOCOL.md`'s `MODEL_END` checks 2, 3 and 5 compare the received load
against them. The F2 gate generates and hash-pins that header, and its
MODEL_END arm synthesizes, routes and simulates the comparator that consumes
it, `rtl/bitgpt_model_end_check.sv` (`F2_FIT.md`); the F2 probe itself does
not consume it. F6 built the device that does: `rtl/bitgpt_model_loader.sv`
receives this image over the wire, stores the 448-byte header, streams the
payload into the engine's footprint memory and drives the same comparator, and
the packed image's SHA-256 below is the one the F6 gate re-checks against this
file (`F6_PROTOCOL.md`).

| constant | value |
|---|---|
| image length | **27,312 bytes** (448-byte header + 26,864-byte payload) |
| image SHA-256 | `a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b` |
| payload SHA-256 | `82d02d5d77c5b989c34991bb1ed42df8cb035c71ea93f9e979813ada893298af` |
| model fingerprint | `85a1925897161e9b` (FNV-1a-64, `src/bitgpt_verify.c` domain) |
| canonical stream | 54,816 bytes, SHA-256 `3ecea1e689fbc91ccc6bba05930451ee220678d93a00e6e71132566d4d98e2fb`; its FNV-1a-64 is the fingerprint above |
| canonical betas | 104 bytes, SHA-256 `59f9c838d47836b15ced0593b0709479fd37188fd707f367ffa7ac0a5b0cbb2e` |

The same values live in [`image_identity.json`](image_identity.json), which is
the machine-readable copy: `tools/check_image.py` reads that file and fails
closed against it, and the F2 gate generates the device header
(`image_bytes`, `image_sha256`, `fingerprint`) from it. The checker parses the
table by row name and requires every value to match its corresponding JSON
field exactly; merely repeating the right digest elsewhere in this document
does not pass. Thus a pin nobody wrote into the spec is a pin nobody reviewed.
`PROTOCOL.md`'s F1 obligation, that the packer's output and the device constant
"move together under review", is discharged by that file.

The five `MODEL_END` checks (`PROTOCOL.md`, "On `MODEL_END` the device
checks, in order") bind to the image as follows: check 1 compares received
length against the host-declared length; check 2 compares that declared
length against the device-pinned 27,312; check 3 reads the fingerprint field
at bytes [96, 104) and compares it against the device's expected
`85a1925897161e9b`; check 4 compares the streaming SHA-256 of the received
bytes against the host-declared digest; and check 5 — the binding — compares
that same computed digest against the device-pinned image SHA-256 above. The
payload SHA-256 lives in the header so a host tool can verify the tensor
bytes without hashing the header that carries the assertion; no `MODEL_END`
check reads it.

## Byte order

Header scalars are **big-endian**, matching `PROTOCOL.md` §3's rule that
protocol scalars are big-endian. Payload values are **little-endian**, and
this is forced, not chosen: the fingerprint hashes the model's raw in-memory
bytes on the (little-endian) certification host, so the canonical byte domain
is little-endian by definition, and encoding the payload any other way would
make the round trip a byte-swapping exercise instead of a decode.

`PROTOCOL.md` §3 requires this layout to be specified explicitly rather than
serialized from host memory, so that the packer is endian-independent. The
packer honors that: every emitted byte comes from explicit shift-and-mask
arithmetic on values, never from copying a `fixed_t`'s memory into the
payload, so the image bytes are the same function of the model on any host.
Its self-check is deliberately stricter than that: it computes the
fingerprint twice, once over raw tensor memory exactly as `bitgpt_verify.c`
does and once over the little-endian canonical stream it is about to write,
and refuses to emit anything if the two disagree. On a little-endian host a
disagreement can only be an encoding bug, which is the check's purpose. On a
big-endian host the raw-memory domain is not the certification domain and the
two diverge by construction, so the packer refuses there too — not because
its output would be wrong, but because it will not ship an image whose
strongest self-check it could not run.

## Header layout (448 bytes)

| offset | size | field | value |
|---|---|---|---|
| 0 | 8 | magic | `IBGPTIMG` (ASCII, no terminator) |
| 8 | 2 | version | 1 (u16 BE) |
| 10 | 2 | header_bytes | 448 (u16 BE) |
| 12 | 4 | image_bytes | 27,312 (u32 BE) |
| 16 | 32 | model_id | `int-bitgpt-alu-d32-relu-s1337-v1` — exactly 32 bytes, no terminator, equal to `models/manifest.json`'s `model_id` |
| 48 | 16 | geometry | 8 × u16 BE: d=32, L=3, H=2, W=6, vocab=17, nsig=5, sig_mod=4, nops=5 |
| 64 | 32 | artifact_sha256 | `7688e3025c5de2bafe9173cabbb45256d5f71e75c5aa6d7b702747f25255f8da` = SHA-256 of `models/alu_d32_relu_s1337.h` = the manifest's `artifact_sha256` |
| 96 | 8 | fingerprint | `85a1925897161e9b` (u64 BE) — the field `MODEL_END` check 3 reads |
| 104 | 32 | payload_sha256 | SHA-256 of bytes [448, 27312) |
| 136 | 2 | section_count | 19 (u16 BE) |
| 138 | 6 | reserved | zero |
| 144 | 304 | section table | 19 entries × 16 bytes, format below |

Section table entry: `offset` u32 BE, `length` u32 BE, `value_count` u32 BE,
`encoding` u8, `layer_count` u8, reserved u16 zero. Encodings: `0x01` ternary,
`0x02` Q16.48 little-endian. Invariants a checker must enforce: sections are
contiguous from offset 448, every offset is 8-aligned, the last section ends
at exactly `image_bytes`, ternary sections satisfy `length × 4 = value_count`,
and Q16.48 sections satisfy `length = value_count × 8`.

## Sections

Sections 1–18 are the eighteen entries of `src/bitgpt_verify.c:143-149`'s
`TENSORS[]` table, in that order, each concatenating its layers in order
(layer-inner, tensor-outer — the fingerprint's iteration order). Section 19 is
the thirteen beta scalars, which the fingerprint deliberately excludes
(`bitgpt_verify.c:179-183`) but the forward pass needs; their order is the
ternary tensors' order, layer-inner, head last: `qkv_w0..2_beta`,
`proj_w0..2_beta`, `fc1_w0..2_beta`, `fc2_w0..2_beta`, `head_w_beta`.

| # | section | offset | length | values | encoding | layers |
|---|---|---|---|---|---|---|
| 1 | qkv_w | 448 | 2,304 | 9,216 | ternary | 3 |
| 2 | proj_w | 2,752 | 768 | 3,072 | ternary | 3 |
| 3 | fc1_w | 3,520 | 3,072 | 12,288 | ternary | 3 |
| 4 | fc2_w | 6,592 | 3,072 | 12,288 | ternary | 3 |
| 5 | head_w | 9,664 | 136 | 544 | ternary | 1 |
| 6 | tok_emb | 9,800 | 4,352 | 544 | Q16.48 LE | 1 |
| 7 | sig_emb | 14,152 | 1,280 | 160 | Q16.48 LE | 1 |
| 8 | seg_emb | 15,432 | 1,280 | 160 | Q16.48 LE | 1 |
| 9 | lnf_w | 16,712 | 256 | 32 | Q16.48 LE | 1 |
| 10 | lnf_b | 16,968 | 256 | 32 | Q16.48 LE | 1 |
| 11 | ln1_w | 17,224 | 768 | 96 | Q16.48 LE | 3 |
| 12 | ln1_b | 17,992 | 768 | 96 | Q16.48 LE | 3 |
| 13 | ln2_w | 18,760 | 768 | 96 | Q16.48 LE | 3 |
| 14 | ln2_b | 19,528 | 768 | 96 | Q16.48 LE | 3 |
| 15 | qkv_b | 20,296 | 2,304 | 288 | Q16.48 LE | 3 |
| 16 | proj_b | 22,600 | 768 | 96 | Q16.48 LE | 3 |
| 17 | fc1_b | 23,368 | 3,072 | 384 | Q16.48 LE | 3 |
| 18 | fc2_b | 26,440 | 768 | 96 | Q16.48 LE | 3 |
| 19 | betas | 27,208 | 104 | 13 | Q16.48 LE | 1 |

The ternary sections hold 37,408 values in 9,352 bytes; the Q16.48 sections
hold 2,176 tensor values plus the 13 betas in 17,512 bytes; 448 + 9,352 +
17,512 = 27,312. These are `MEMORY.md`'s numbers exactly: its tensor census
counts 37,408 ternary weights in 9,352 bytes and 17,512 non-ternary bytes
(the 2,176 fixed-point parameters plus the 13 betas the manifest's 39,584
excludes), totalling the same 26,864-byte payload.

## Ternary encoding (`0x01`)

Four values per byte, two bits each, **LSB-first**: value index `i` lives in
byte `i >> 2` at bit positions `[2*(i&3)+1 : 2*(i&3)]`. Codes: `00` = 0, `01`
= +1, `10` = −1, `11` = **invalid** — a loader or checker that meets code
`11` must reject the image, not map it to a value. Every ternary tensor's
per-layer length is a multiple of four values, so sections contain no partial
final byte and no padding bits exist to police.

## Q16.48 encoding (`0x02`)

Eight bytes per value, two's-complement `int64` in Q16.48, little-endian —
byte `k` of a value is bits `[8k+7:8k]`. This is the raw memory image of a
`fixed_t` on the certification host, which is what makes the canonical
reconstruction below a concatenation rather than a conversion.

## Why the fingerprint is not the gate

The round trip below proves the image is *a* well-formed encoding of *a*
model whose 18 mutable tables hash correctly. It does not prove the image is
**the** canonical one, and F1 must not be read as claiming otherwise. Two
holes, both structural rather than incidental:

- **The betas are outside the fingerprint domain.** `bitgpt_verify.c:179-183`
  excludes the 13 `*_beta` scales by design, and each one multiplies an
  entire BitLinear output. An image with a perturbed beta, its
  `canonical_betas.bin` perturbed to match, and its payload digest re-sealed
  satisfies every structural check, decodes cleanly, and reproduces
  `85a1925897161e9b` — while computing a different function. This is not
  hypothetical: battery case `beta_coordinated_reseal` constructs this
  attack and requires rejection by the whole-image identity check.
- **FNV-1a-64 is not cryptographic.** `PROTOCOL.md` already says it resists
  accident, not intent, so even the 18 hashed tables are only pinned against
  corruption by the fingerprint.

So the binding is the **device-pinned SHA-256 over the whole image**, checked
last — the same ordering, and the same reasoning, as `MODEL_END`'s check 5
sitting behind checks 1 through 4. Passing every earlier check while failing
this one is possible and must still be rejected. What that binding
establishes is image identity and nothing more; F3 to F7 test behavioral
conformance separately on finite vectors, ending on silicon (`F7_SILICON.md`).

## Canonical stream and the round trip

The canonical stream is sections 1–18 decoded back to the fingerprint's byte
domain: each ternary value as one two's-complement `int8` byte (−1 = `0xff`),
each Q16.48 value as its eight little-endian bytes. That is 37,408 + 2,176×8
= 54,816 bytes, and running `bitgpt_verify.c`'s FNV-1a-64 over it — offset
basis 1469598103934665603, prime 1099511628211, the pinned nonstandard basis,
not the textbook constant — must yield `85a1925897161e9b`. The packer writes
this stream to `canonical.bin` (and the betas to `canonical_betas.bin`,
104 bytes, outside the fingerprint); the checker rebuilds both from the image
alone and byte-compares. That comparison, plus the fingerprint recompute, is
the round-trip gate.

## Tools and gate

- `make image` — compiles `tools/pack_model.c` (which `#include`s the pinned
  model; the compiler is the parser) and packs into
  `build/development/fpga/`. The packer self-checks before writing anything:
  geometry against the published constants, every ternary weight in
  {−1, 0, +1}, section arithmetic against the published sizes, and the double
  fingerprint described above. Every write happens after every validation and
  construction check, so those failures emit nothing. An I/O failure during
  the three sequential writes can leave a prefix of the artifact set; callers
  must stop on the nonzero exit and retry in a fresh output directory. The
  stability gate below does exactly that.
  It prints the image length and SHA-256 and a `PACK=PASS` line. The packer
  deliberately does **not** enforce `image_identity.json`: it is the
  producer, and a proposed format change must be able to emit bytes for
  inspection. The gate refuses those bytes until the identity pin is updated.
- `make image-check` — runs `tools/check_image.py`, an independent
  stdlib-only validator built from this document's constants, plus its
  nineteen-case malformed battery, then packs twice more into fresh
  directories and requires all three artifacts byte-identical across all
  three packs. Emits
  `IMAGE_IDENTITY=PASS`, `IMAGE_CHECK=PASS`, `IMAGE_BATTERY=PASS`, and
  `IMAGE_STABILITY=PASS`.

The battery's cases, each of which must be rejected with its own specific
named error: truncation, bad magic, bad version, bad header size, lying
`image_bytes`, wrong model id, wrong geometry, tampered artifact hash,
tampered fingerprint field, tampered payload, misordered section table,
invalid ternary code with a re-sealed payload hash, tampered fixed-point
value with a re-sealed payload hash, tampered `canonical.bin`, tampered
`canonical_betas.bin`, the coordinated beta mutation described above, a
tampered identity pin (proving the checker reads the file rather than a
hard-coded constant), an identity pin inconsistent with the checker's own
spec constants (proving the pin cannot unilaterally bless a differently
shaped image), and a falsified published-constant row in this document
(`identity_publication_field`, proving the checker reads the publication
table rather than trusting it).

Both targets write only below `build/development/` and neither touches the
certification gate: `make check-full` is unchanged and must still pass
whenever the image tooling changes.
