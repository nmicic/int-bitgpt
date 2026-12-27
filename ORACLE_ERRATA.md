# Pinned oracle errata and limitations

The files named by `ORACLE.sha256` are copied byte-for-byte from the certified
source and are intentionally not edited during bootstrap. This document
records documentation defects or frontend limitations discovered after the
pin. None changes the executed oracle, model fingerprint, battery hash, or
certificate.

For conformance work, executable behavior is normative.

## E-001 — `fp_safe_exp` overview has the wrong clamp interval

The API overview near the top of `include/fp_math.h` describes
`fp_safe_exp(x)` as clamping to `[-50,30]`.

The implementation instead does exactly this:

- if `x > +10`, replace it with `+10` and evaluate `fp_exp(+10)`;
- if `x < -10`, return zero;
- otherwise evaluate `fp_exp(x)`.

The implementation's nearby detailed comment correctly explains the ±10
choice. FPGA and MCU ports must implement the ±10 behavior. Primitive vectors
must cover values just below, at, and just above both boundaries.

## E-002 — verifier comment cites historical model fingerprints

The comment above `fingerprint()` in `src/bitgpt_verify.c` cites
`2029174846cf3fa4` and `68396c6cc7ad50a3`. The comment labels them only `d32`
and `d64`, and lists "all mutated-model 9th-field values" as a separate class.
The [GELU checkpoint](models/README.md) now included for the experiments
reproduces `2029174846cf3fa4`. The historical d64 model is outside this
release. The comment explains why the byte order must stay fixed.

The canonical ReLU model fingerprint is `85a1925897161e9b`, as printed by the
executed verifier and pinned in `models/manifest.json`.

## L-001 — `bitgpt_int dump` is not a complete acceptance-vector producer

The battery covers widths 8, 16, 32, 48, and 64. The `dump` frontend cycles
only through 8, 16, and 32 because it was written for Torch parity sampling.

FPGA phases must use dedicated vector producers that call the canonical
forward/oracle code and explicitly cover every required width, intermediate
barrier, and edge case. `dump` output alone cannot support an RTL parity claim.
