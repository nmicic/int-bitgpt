# Which changes preserve a learned arithmetic function?

**All 32 individual sign flips passed. Flipping the first 16 coordinates
together broke addition. Flipping all 32 restored correct answers.** This
happened on one ternary transformer that processes bits least-significant
first. Preserving answers on the original model one change at a time gives
no guarantee about a combination.

[Int-BitGPT](../../README.md) · [Checkpoints](../../models/README.md) · [Citation](../../citation.md) · [Apache-2.0](../../LICENSE)

## A seven-bit example

Run this from `experiments/transformations/` with Python 3.10+ and a C compiler.

```sh
python3 check.py --example
```

The [original model](../../models/alu_d32_gelu_s1337.h) adds 62 and 14 to give 76. The
[transformed model](gen_gauge.py) gives **12**. The first six bits agree.
The seventh bit, worth 64, changes from one to zero.

## Results

The model uses a 32-dimensional residual stream. A swap exchanges two
coordinates in every affected tensor. A sign flip negates a coordinate
and adjusts the weights that read or write it. The generator also adjusts
the normalization biases. Subtracting the mean in LayerNorm couples
coordinates, so a single flip need not preserve the computation.

| Transformation | Models with all answers correct | Unchanged output rows per model |
| --- | ---: | ---: |
| Swap neighboring coordinates | 31 of 31 | 121,508 |
| Flip one coordinate | 32 of 32 | 0 |
| Flip two neighboring coordinates | 31 of 31 | 0 |
| Flip coordinates 0 through 15 | 0 of 1 | 0 |
| Flip all 32 | 1 of 1 | 118,007 |

An output row contains 17 fixed-point logits. A row changes when **at
least one** entry changes. The model picks a bit by comparing only two
entries. A changed row can still select the right bit. In particular,
the full flip changes 3,501 rows and gets every decision right.

The prefix experiment flips coordinates in order starting at zero. The
number of errors rises and falls. With seven coordinates flipped, 18
checks fail. Eight flipped coordinates give zero failures. Nine give
47. At length 12 the model again passes. Flipping the first 16 coordinates causes
seven failed checks, all on addition. Four fail at bit index 6 and three at
index 8. The first failing width is seven bits.

[All 109 transformations](results/coordinates.csv) · [Verifier](bitgpt_e2dump.c)

## Reproduction

```sh
python3 check.py                        # Validate the recorded table
python3 check.py --replay prefix 0 16   # Rebuild and compare both models
make -C ../.. experiments-manifest   # Verify both manifests from the root
```

To replay any other row, use the three leftmost fields as arguments.
For example, `--replay single 0 1` flips coordinate zero. The checker
rebuilds the header, matches its SHA-256, compiles the integer verifier
and compares every output vector with the parent at the same input key.
It checks both the program's exit code and its terminal verdict. Temporary
files occupy about 90 MB during a replay.

The stored rows combine the adjacent swaps and single flips, adjacent
double flips, half and full flips and prefixes of lengths 3 through 15.
The first two prefix lengths are already covered by single and pair rows.
`failures` counts wrong result bits on the prescribed inputs.
`decision_changes` compares bits with the correct parent. `equal_rows`
counts identical full vectors. A model receives `CERT` only when all five
operations pass. The diagnostic fingerprint excludes some model values,
so the generated header digest is recorded separately.

## Why these checks suffice

At each step the input contains an operation, operand bits and earlier
result bits. Three window-six attention layers use at most 16 recent tokens
plus the operation. For each operation, the verifier checks all input
pairs through five bits. For longer inputs it checks all four significance
phases, the visible suffix and both possible incoming carries or borrows
for addition and subtraction. Assuming correct earlier answers, the next
decision falls within these cases. This gives an inductive check of the
five operations at every positive width. The 121,508 verifier rows can
repeat a visible suffix. Their counts do not estimate random-input accuracy.

## Scope

This study covers one [GELU checkpoint](../../models/alu_d32_gelu_s1337.h), trained with
seed 1337. It is the same model as in the [readout mutation study](../mutations/README.md). The
ReLU retrain in Int-BitGPT has different weights. Results apply to these
coordinate changes and this implementation. The experiment neither
establishes behavior of language models nor explains the internal cause of
every changed logit. This independent work has not been peer reviewed.

Hidden-unit permutations are a known symmetry used in work such as
[Git Re-Basin](https://arxiv.org/abs/2209.04836). The earlier
[int-llm coordinate study](https://github.com/nmicic/int-llm-coordinate-permutation)
examined reordering in language models. Here the swaps serve as controls.
The sign changes test whether agreement on every bit can survive numerical
differences, and whether such agreement survives combining changes.

[Weight mutations](../mutations/README.md) · [Source notes](../../PROVENANCE.md)
