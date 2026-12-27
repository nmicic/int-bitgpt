# Relationship to the int-llm series

## Why a different model was needed

The starting point was `int-llm`, an integer-only MicroGPT-style language model
built around Nenad Mićić's `fp_math.h`. The next question concerned model
mutations and transformations: which changes preserve behavior, and what does
"preserve" mean?

A language-model experiment can compare internal values, logits, greedy tokens,
sampled text or loss. These are different equivalence claims. Passing a finite
text corpus does not normally establish correctness or equivalence on every
possible stream. The language model remained a useful empirical baseline,
but it was not an appropriate compact exact domain for the intended tests.

BitGPT keeps the integer-transformer foundation and changes the task to
arithmetic and bitwise transduction. It consumes
`OP, a[0], b[0], r[0], a[1], b[1], r[1], ...`. AND, OR and XOR supply
state-free controls; ADD and SUB expose carry and borrow. Every expected bit
has an exact truth function. Local attention bounds the receptive field,
allowing reachable-context enumeration and an induction argument for valid
streams of arbitrary width.

This is still a learned transformer. Task correctness does not imply identical
logits or internal states between checkpoints, and a finite battery is not a
replacement for the verifier.

## What is shared and what changed

| Aspect | int-llm language substrate | BitGPT substrate |
| --- | --- | --- |
| Task | Character/language modeling | Arithmetic and bitwise transduction |
| Stream | Language tokens | Operation and LSB-first bit tokens |
| Main matrices | Conventional learned matrices | Ternary `{-1, 0, +1}` matrices |
| Behavioral evidence | Named finite corpus and comparisons | Known truth function, local enumeration and induction |
| Shared foundation | Integer C inference and fixed-point arithmetic | Same foundation, different model and theorem |

## From the experiment to the hardware

The [GELU checkpoint](models/alu_d32_gelu_s1337.h) was the parent for the
[weight experiments](experiments/mutations/README.md) and
[coordinate changes](experiments/transformations/README.md). The
[ReLU retrain](models/alu_d32_relu_s1337.h) became the default integer
reference for the [FPGA implementation](ports/fpga/README.md). Both
checkpoints are included so the results can be reproduced with their
original weights. Training is outside the scope of this distribution.

The [int-llm](https://github.com/nmicic/int-llm) project supplied the
fixed-point library. The [earlier hardware project](https://github.com/nmicic/int-llm-verilog)
supplied a few reusable modules identified in the [RTL source map](ports/fpga/PROVENANCE.md).
The two hardware projects run different models. Neither external repository is
required to build this one.

## Related work

The idea of reducing a learned algorithm to finitely many local checks
has a precedent. [Cai, Shin and Song](https://arxiv.org/abs/1704.06611)
used recursion to make verification tractable for neural programs,
including grade-school addition. [Sketchpad](https://arxiv.org/abs/2611.04434),
posted in November 2026, checks every allowed view of a bounded region
of an external worksheet. The verifier and the main experiments here
date from August and September 2026 and were developed independently.

Here the bound comes from the transformer's local attention, the repeating
significance labels and the bit-stream format. The previous answer is
itself part of the next input. The [certificate](docs/CERTIFICATE.md)
checks the exported integer weights and uses induction to justify this
feedback. The hardware port has separate [simulation and device evidence](ports/fpga/README.md).

[Price, Zaremba and Sutskever](https://arxiv.org/abs/1611.00736) found
that Neural GPUs that generalize to arbitrarily long numbers can still
fail on highly symmetric, atypical inputs. The
[mutation study](experiments/mutations/README.md) grades a sampled test
battery against the exhaustive check on edited copies of one model.

[Microsoft BitNet](https://github.com/microsoft/BitNet) is related work
on ternary weights and BitLinear layers.
