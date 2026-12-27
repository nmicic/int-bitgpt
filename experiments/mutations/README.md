# When a 240-case arithmetic test misses a wrong answer

**One model passed 240 tests and then returned 114 for `123 + 55`.**
It should give 178 at all three widths the test covers. Among 495 ways
to change four of 12 selected weights, 18 broke the model. The test
missed 17 of them.

[Int-BitGPT](../../README.md) · [Checkpoints](../../models/README.md) · [Citation](../../citation.md) · [Apache-2.0](../../LICENSE)

This study uses one small ternary arithmetic transformer with integer inference.
Its input consists of pairs of bits and previously predicted results, starting
at the least significant bit. The task is to compute AND, OR, XOR, ADD or SUB
at any width. The model is the **GELU** checkpoint `alu_d32_s1337`. The ReLU
retrain in Int-BitGPT has different weights. These counts apply only to the
GELU checkpoint and the edits defined here.

## Try the counterexample

From this directory, with Python 3.10+ and a C compiler, run

```sh
python3 check.py --example
```

The [example](readout/example.c) changes four ternary weights in the output
layer. It runs the original [240-case test](readout/n1d_screen.c) and then
feeds both models the same addition, using each model's own answers as
feedback. The first six bits agree. At seven bits, the sum wraps to
`178 mod 128 = 50`, while the edited model gives 114. At 8, 16 and 32 bits
the sum fits, and the edited model still gives 114.

In eight bits the correct result is `10110010` and the edited one is
`01110010`, written most-significant bit first. Two bits differ even though
the verifier finds just **one** wrong decision with correct prior answers.
The example reruns the final column twice. Feeding back the wrong bit 6
gives zero at bit 7. Correcting only that feedback makes the model predict
one at bit 7. The second error depends on the first.

## How often did the test miss a failure?

The output rows for zero and one differ in exactly six columns, with
opposite signs in each. Reversing all 12 signs exchanges the rows. We
tried every subset of these edits, including the original model and the
complete exchange. This concentrates the experiment on weights that
directly decide the bit. It is a deliberately selected set of changes.

The battery uses 16 input pairs for each of five operations at 8, 16 and 32 bits.
The verifier checks correctness for every valid width by induction. Both
measurements use the same integer arithmetic.

| Number of edited weights | Models | Failed verification | Caught by the battery | Missed by the battery |
| --- | ---: | ---: | ---: | ---: |
| 0–3 | 299 | 0 | 0 | 0 |
| 4 | 495 | 18 | 1 | 17 |
| 5 | 792 | 358 | 208 | 150 |
| 6–12 | 2,510 | 2,510 | 2,510 | 0 |
| **Total** | **4,096** | **2,886** | **2,719** | **167** |

The test caught 94.2% of all failing models but just 5.6% at four edits.
The overall rate is dominated by larger changes. **Four is the minimum
within these 12 choices.** The experiment does not bound the minimum over
all possible edits elsewhere in the network.

The 17 missed four-edit models each fail between one and eight verifier
rows. The single one the test caught fails 161. Mask 77, the example
above, fails just one row for addition. Multiple inputs can reach that row.

The 1,210 certified models include the original. Every other certified
model changed at least one of the recorded 17-value output vectors. Correct
bits and identical numerical outputs are therefore different criteria.
[All 4,096 classifications](results/readout.csv) · [First failed test per mask](results/battery.csv)

## Was the test unusually unlucky?

A later follow-up kept the checkpoint and all edits fixed. After the
original 240 cases, the same pseudorandom generator produced 128 further
batteries without resetting. Each used the same mix of operations and widths.

- 109 of 128 missed exactly 17 of the 18 four-edit failures.
- 126 of 128 missed mask 77, the model that gives 114.
- Across those 128 batteries the test detected 93.9% of all failing
  variants and 9.4% of failing four-edit variants, counting each
  battery–variant pair once.

[Per-battery records](results/batteries.csv) include the original at index 0.
The replay checks its first failing test on every mask. For mask 77 it
also checks the first failing test against the original model-feedback
screen in all 129 batches. This is a sensitivity check on the choice of
operands for one test design and one checkpoint.

## What about a single edit anywhere?

In a separate experiment, each of the 37,408 ternary weights was replaced
by each of its two other allowed values. The recorded verifier accepted
**74,816 of 74,816** transitions. A second complete run, from 26 to 30
August 2026, built the same verifier and model with GCC 13.3 and
`-O2 -fwrapv` on x86-64 Linux. It recorded a fingerprint of each edited
model, and its verdict for every edit was identical to the first run's. In
December 2026, 235 of these certificates were rerun on macOS arm64 with
Apple clang: all 128 edits at `head_w` flat indices 32 to 95 and 107
sampled across all other tensor groups. Every verdict and fingerprint
matched. The experiment covers changes to one ternary weight at a time. It
excludes the fixed-point parameters, storage faults and changes to multiple
weights. Some output rows are never used in the two-token decision. The
exhaustive count includes them.
[Single-transition records](results/single.csv) ·
[Second run with fingerprints](results/single-confirm.csv)

## Reproduction

```sh
python3 check.py                # Check coverage, joins and aggregate counts
python3 check.py --readout      # Recompute the 4,096 results using the model
python3 check.py --repeat       # Replay all 129 batteries and the mask 77 control
python3 check.py --single 0     # Rerun one single-weight certificate and compare its fingerprint
make -C ../.. experiments-manifest   # Verify both manifests from the root
```

Run these commands from `experiments/mutations/`. The table checks need only
Python. The model replays compile into a temporary directory. To repeat the
entire single-weight campaign, `--single all` runs 74,816 certificates
sequentially and can take weeks. The quick check verifies membership against
the model, reads the recorded outcomes of both runs and checks that they
agree.

### Verification method

The [verifier](readout/bitgpt_verify.c) checks 1,364 short prefixes per
operation. Three layers of window-six attention see at most 16 recent tokens
plus the operation. For longer inputs the oldest visible column contributes
only its B bit and result. The verifier considers four repeating position
phases, the four choices of that column's inputs, five subsequent input pairs
and, for ADD and SUB, both incoming carries or borrows. Given correct earlier
results, this covers every possible next decision. The 121,508 checks include
repeated visible windows, so a failed-row fraction is not an input probability.

The [readout replay](replay/readout.c) realizes each case as an actual stream,
including lower bits to generate an incoming carry or borrow. It reuses the
model's forward pass, capturing its quantized head input and scale. The edited
weights affect only the final two output rows. Each row has 64 possible
versions, so the replay can evaluate all 4,096 combinations from one forward
pass per case. Until the first error, correct feedback and model feedback are
identical. This also lets it recover the first failing battery case for each
mask. The check shares the model implementation with the original experiment.

### Reading the tables

- In `readout.csv`, bits 0–5 of `mask` negate columns 10, 11, 22, 23, 25 and
  26 of output row 1. Bits 6–11 negate the same columns of row 2. Mask 77
  selects bits 0, 2, 3 and 6. `silent=1` means the battery passed.
  `fail_case` counts from zero, with −1 for no failure.
- `wrong_decisions` counts erroneous bit decisions on verifier rows with
  correct prior bits. `changed_logit_rows` counts rows where the output vector
  differs from the original in at least one entry. `fp` is a diagnostic
  fingerprint. The file joins the recorded task and output comparisons by
  mask, edit count, fingerprint, return code and verdict.
- In `single.csv`, the original field `mask` means the replacement ternary
  value. `idx` is a flat zero-based index in the named tensor at `layer`.
  `s1` indicates a battery pass. The original fingerprint column is empty.
  `CERT` with exit 0 denotes success and `NOCERT` with exit 1 denotes a
  detected failure.
- `single-confirm.csv` has the same columns and rows. As in `single.csv`,
  `mask` is the replacement value. `fp` is the verifier's fingerprint of the
  edited model. The unedited model's fingerprint is `2029174846cf3fa4`.

The archived single-edit and readout verifiers are distinct versions.
Both recorded single-edit runs used GCC 13.3 on x86-64 Linux, the second
with `-O2 -fwrapv`. The readout runs used GCC 13.3 with `-O2 -fwrapv`. Local
replays use `cc -O2 -fwrapv`.
Arithmetic behavior outside these profiles and transfer to language models
remain open. This independent study has not been peer reviewed.

## Related work

[BFAVerifier](https://arxiv.org/abs/2502.16286) studies changes to bits
in the storage of quantized networks. Our edits replace a ternary weight
directly. The arithmetic task gives an exact reference for grading the
test battery against every edit in a small, defined population.

## Related files

[Model header](../../models/alu_d32_gelu_s1337.h) · [Source notes](../../PROVENANCE.md) ·
[Notices](../../NOTICE) · [Coordinate transformations](../transformations/README.md)
