# Int-BitGPT

**What can you change in a trained transformer and still get exactly the
same answers?** Int-BitGPT is a 39,584-parameter transformer that adds,
subtracts and computes AND, OR and XOR one bit at a time. Its short
attention window lets us check every possible next decision and prove
correctness for inputs of any positive width.

Nenad Mićić · [ORCID](https://orcid.org/0009-0005-6816-8621) · [Citation](citation.md) · [DOI](https://doi.org/10.5281/zenodo.25692137) · [Apache-2.0](LICENSE)

[Weight mutations](#weight-mutations) · [Coordinate transformations](#coordinate-transformations) · [Try it](#try-it) · [How the proof works](docs/CERTIFICATE.md) · [FPGA implementation](ports/fpga/README.md)

## Weight mutations

A ternary weight can be −1, 0 or +1. We tried both alternative values for
each of the GELU checkpoint’s 37,408 ternary weights, changing one weight at
a time. **The all-width verifier accepted all 74,816 single edits in two
complete runs.** The second recorded a fingerprint for each edited model, and
any one of them can be rerun.

The output weights for zero and one differ in just six columns. We tested
all 4,096 combinations of sign flips across those 12 weights. The verifier
found errors in 2,886 variants. A suite of 240 arithmetic tests caught
94.2% of those failures overall, yet **missed 17 of the 18 failures
involving just four edits**. One variant passed all 240 tests and returned
**114** for `123 + 55` instead of 178.

[Mutation study, counterexample and results](experiments/mutations/README.md)

## Coordinate transformations

The model chooses a bit by comparing two of its 17 output scores. How much
can those scores change while the answers stay correct?

We swapped pairs of internal coordinates or flipped their signs, adjusting
the corresponding weights and biases throughout the model. All 31 swaps
of neighboring coordinates preserved every score exactly. **All 32
individual sign flips preserved every answer.** Yet each flip changed at
least one score in all 121,508 checks.

The same flips can fail when combined. Flipping the first 16 coordinates
together made `62 + 14` return **12** instead of 76 at seven bits. Flipping
all 32 restored every correct answer, with 3,501 score vectors still
different from the original.

[Transformation study and all 109 variants](experiments/transformations/README.md)

Both studies used the same [GELU checkpoint](models/README.md) without
retraining. The results apply to this model and the changes tested.

## Try it

Use GNU Make, Python 3.10+ and GCC or Clang on macOS or Linux. Both
checkpoints are included. No model download, Python packages or board are
needed for the examples.

```sh
make demo
```

The demo reproduces both failures above. It checks the four-weight edit
(mask 77) at 7, 8, 16 and 32 bits and the 16-coordinate flip at seven bits.

To run your own inputs, use `make calc` or keep the binaries from `make demo`.
The arguments are the operation, width and two unsigned decimal operands.
The width is 1–64 bits, and both operands must fit in it. Addition and
subtraction wrap at that width.

```sh
./build/development/calc add 8 123 55       # ReLU, 178
./build/development/calc-gelu add 7 123 55  # GELU, 50
./build/development/calc sub 8 0 1          # ReLU, 255
./build/development/calc xor 8 170 85       # ReLU, 255
```

## What the model sees

The input starts with the operation. For each column, least-significant bit
first, the transformer reads an A bit and a B bit. It predicts one result
bit and receives its own prediction before reading the next pair.

```text
         column 0    column 1    column 2
[ADD]    a0 b0 r0    a1 b1 r1    a2 b2 r2   ...
               ↑           ↑           ↑
          predicted result bits fed back into the stream
```

This format makes arithmetic tractable. The previous pair and its result
determine the outgoing carry or borrow. The transformer gets no carry label.
Three layers of local attention can see at most 16 recent tokens plus the
operation, and position labels repeat every four columns.

The [C verifier](src/bitgpt_verify.c) checks 121,508 cases for a fixed set
of weights. If all earlier answers were right, the next decision is covered
by one of those cases. Induction extends the check to valid streams of any
positive width. The [certificate walkthrough](docs/CERTIFICATE.md) explains
the assumptions, repeated cases and the distinction from the 64-bit interface.

## Two checkpoints, three experiments

Both checkpoints have three layers, two attention heads, 32 residual
coordinates and a six-token local window. Of the 39,584 parameters, 37,408
are ternary weights. Inference uses signed Q16.48 arithmetic and 13 additional
BitLinear scales.

| Checkpoint | Experiment | What was compared |
| --- | --- | --- |
| GELU | [Weight mutations](experiments/mutations/README.md) | Sampled tests against the all-width verifier |
| GELU | [Coordinate transformations](experiments/transformations/README.md) | Correct bits and complete output vectors against the original model |
| ReLU retrain | [FPGA implementation](ports/fpga/README.md) | SystemVerilog against the integer C reference |

## Reproduce the results

Run these commands from the repository root.

| Command | What it checks |
| --- | --- |
| `make demo` | Source and data hashes, recorded table coverage, both calculators and two failing examples |
| `make check` | ReLU source hashes, parameter count, matching native and portable test results and native certificate |
| `make check-full` | All of the above plus the portable ReLU certificate and the original GELU certificate |
| `make replay` | All 4,096 readout variants, 129 test batteries, one single-weight certificate and both the 16- and 32-coordinate comparisons |
| `make image-check f7-selftest` | Image packing, round trips, malformed images and board-free protocol tests |
| `make links-check` | Relative documentation links in the checkout or source archive |
| `make help` | All targets, including FPGA simulation and hardware commands |

`make check-full` and `make replay` can take several minutes. The quick
checks confirm that the stored records of both single-weight runs cover all
74,816 edits exactly once and agree. They do not recompute them. The
[mutation instructions](experiments/mutations/README.md) explain how to
rerun any of those certificates individually. Builds go under
`build/development/`. Experiment replays use temporary directories.

## What ran in hardware

The ReLU model ran on an Icepi Zero at 50 MHz with a 27,312-byte model image.
The [ECP5 simulations](ports/fpga/F6_PROTOCOL.md) covered 1,894 engine
vectors. Nine were accessible over the board protocol. The
[physical test](ports/fpga/F7_SILICON.md) covered six valid operations,
three error requests and 122 of 125 transcript cases on one device.
A rerun on 22 December 2026 reproduced every asserted figure, and its logs
are included. One 64-bit addition took 273,067,592 cycles, about 5.46
seconds at 50 MHz. The port is useful for comparing fixed-point
implementations. A conventional adder is much faster.

The all-width argument applies to the C model. Hardware evidence is finite.
The iCE40UP5K work covers a memory and arithmetic probe only.
See [build requirements](ports/fpga/EVIDENCE.md) and the
[porting guide](ports/fpga/PORTING_GUIDE.md).

## Background

This independent research grew out of [int-llm](https://github.com/nmicic/int-llm).
It has not been peer reviewed. The [project history](HISTORY.md) places it
alongside earlier work on neural arithmetic and ternary weights.

- [Model specification](SPEC.md), [numeric semantics](docs/ORACLE_SEMANTICS.md) and [errata](ORACLE_ERRATA.md)
- [Source and data provenance](PROVENANCE.md), [FPGA sources](ports/fpga/PROVENANCE.md) and [notices](NOTICE)
- [Contribution guide](CONTRIBUTING.md), [CI](.github/workflows/check.yml) and [security policy](SECURITY.md)
