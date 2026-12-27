# Provenance

The author extracted the integer BitGPT oracle from the mutation experiments
on 2026-08-29. This snapshot includes everything needed for local verification.
It uses the five SHA-256 pins in [ORACLE.sha256](ORACLE.sha256), the verifier,
the test battery and the [whole packed-image identity](ports/fpga/image_identity.json).
A matching fingerprint alone does not authenticate all model values.

BitGPT is Nenad Mićić's independent model. Microsoft BitNet is acknowledged as
related ternary/BitLinear work; no source file in this bootstrap was copied
from `bitnet.cpp`.

For a public comparison of the eight FPGA donor files see the
[source map](ports/fpga/PROVENANCE.md).
The [integer reference project](https://github.com/nmicic/int-llm) documents the
fixed-point library.

## Lineage from `int-llm`

The project originated in an attempt to perform mutation and structural
transformation experiments on the integer MicroGPT model from the `int-llm`
series. MicroGPT remained a useful empirical substrate, but its language task
did not provide a compact exact behavioral domain over which silent mutations
or function-preserving transformations could normally be proven.

BitGPT was created to retain the integer transformer foundation while changing
the task to exact arithmetic and bitwise transduction. Its known truth
function, local receptive field, and recurrent bit-stream protocol permit
reachable-context enumeration and induction. See `HISTORY.md` for the full
model and repository lineage.

## Oracle sources

The following files are byte-for-byte copies of the original arithmetic
model implementation and verifier.

- `src/bitgpt_int.c`
- `src/bitgpt_verify.c`
- `include/bitgpt_model.h`
- `include/fp_math.h`

Comments inside the pinned and archived sources are kept verbatim and may
refer to files, make targets or notes of the author's working repositories
that are not in the release, such as `make determinism` or
`tools/bitgpt_census.c`.

## Model artifacts

`models/alu_d32_relu_s1337.h` is the unchanged export of the 10,000-step
ReLU retrain. The companion studies use the earlier GELU checkpoint. The
weights are distributed under Apache-2.0 with the rest of the repository; the
training and export code and the original PyTorch checkpoints named in the
headers are not part of this release.

The GELU export `alu_d32_s1337.h` is stored without byte changes as
[alu_d32_gelu_s1337.h](models/alu_d32_gelu_s1337.h). The
[checkpoint guide](models/README.md) lists the separate selectors.
The [experiment manifest](experiments/MANIFEST.sha256) covers the GELU
header, experiment code and result tables. Both experiments share the same
[fixed-point library](include/fp_math.h), also available in the author's
[integer reference project](https://github.com/nmicic/int-llm/blob/0b4b6d04eb3e9e969d125804a154309eed3be9de/fp_math.h).

## Experimental data

- The [single-weight table](experiments/mutations/results/single.csv) retains
  its original CRLF bytes. The [first failed test per mask](experiments/mutations/results/battery.csv)
  retains its original LF bytes. The [combined readout table](experiments/mutations/results/readout.csv)
  joins task and score comparisons by mask, edit count, fingerprint and verdict.
- The [second single-weight run](experiments/mutations/results/single-confirm.csv)
  (26 to 30 August 2026) adds the fingerprint of each edited model. It also
  retains its original CRLF bytes, SHA-256
  `41d0ea1a4dd02726343aa9c8927f6e7dae881805a4abcb802745a57e6c5f7200`.
- [Single-weight sources](experiments/mutations/single/) preserve the original
  computation. The [readout verifier and battery](experiments/mutations/readout/)
  are from the output-layer study. The [instrumented header](experiments/mutations/replay/bitgpt_model.h)
  captures the input to the final layer. The compact replay, worked examples
  and [128 further batteries](experiments/mutations/results/batteries.csv)
  are later reproduction and sensitivity checks.
- The [coordinate table](experiments/transformations/results/coordinates.csv)
  combines the swap, sign-flip and prefix measurements. The original
  [generator](experiments/transformations/gen_gauge.py) and
  [verifier](experiments/transformations/bitgpt_e2dump.c) are retained.
  The replay checker compares the input keys as well as output vectors.

## ReLU reference results

- 39,584 parameters, including 37,408 ternary weights.
- Output battery hash: `67075bf733e8e838`.
- Model fingerprint: `85a1925897161e9b`.
- Full verifier: zero failures for and/or/xor/add/sub; certificate for every
  width under the valid stream semantics.

Run `make check` to reproduce these observations. Each FPGA gate that
consumes the oracle also rechecks the five source hashes before running.
The FPGA build checks additionally record the Git revision they tested.
