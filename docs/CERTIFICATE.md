# How the all-width check works

The two [checkpoints](../models/README.md) share the same stream format
and attention geometry. The argument below applies to each separately,
using that checkpoint's weights, activation function and [integer arithmetic](ORACLE_SEMANTICS.md).
On a valid stream the model
predicts one result bit after each operand pair. Ties select zero. At width
`n` the result consists of exactly `n` bits. Overflow and the final borrow
are discarded. The five operations are AND, OR, XOR, ADD and SUB.

## Why finite verification suffices

1. **Local dependence.** A layer attends to the current token, at most five
   preceding tokens and the operation. Its other computations are per token.
   The operation token is causal and independent of later tokens. Three
   layers give a dependence on at most `1 + 3 × 5 = 16` recent stream tokens
   plus the operation. Removing an earlier prefix cannot affect the final
   decision once those 16 tokens and their significance labels are fixed.
   The ring buffer implements this window. It carries no extra recurrent state.
2. **Feedback.** The next pair arrives after the previous result. For ADD
   and SUB the incoming carry or borrow at bit `j` is
   `a[j] XOR b[j] XOR r[j]`. That bit and the operands determine the next
   carry or borrow. Thus the task itself has a short local solution in this
   encoding. The model receives no separate carry label.
3. **Base cases.** For result indices 0 through 4, enumerate both input
   prefixes from the beginning. There are `4 + 16 + 64 + 256 + 1024 = 1364`
   cases per operation. The verifier supplies correct earlier result bits.
   This is valid by induction starting with the empty prefix.
4. **Inductive step.** For any later result, the visible suffix starts with
   the B and result tokens of the oldest partial column. Four complete
   columns and the current A and B follow. The verifier enumerates five
   pairs of operand bits, both operands of the partial column, and every
   possible incoming state there. Significance repeats every four columns.
   When a carry or borrow cannot occur at the first instance of a phase, it
   can be realized one period later by a suitable lower pair.
5. **Conclusion.** Assume all earlier predictions in a valid stream were
   right. The current visible suffix is one of the checked cases, so the next
   bit is right too. This establishes correctness for every finite width.
   It applies to the stream model as specified. The C code indexes tokens
   with an `int`, and the calculator accepts 1–64 bits.

See [the verifier](../src/bitgpt_verify.c) for the enumeration and
[the model](../include/bitgpt_model.h) for the actual token computation.
The truth function supplies expected answers during verification. During
inference, `run_op` feeds back the model's own predictions.

## What the counts mean

| Operation | Base cases | Step cases | Total checks |
| --- | ---: | ---: | ---: |
| AND | 1,364 | 16,384 | 17,748 |
| OR | 1,364 | 16,384 | 17,748 |
| XOR | 1,364 | 16,384 | 17,748 |
| ADD | 1,364 | 32,768 | 34,132 |
| SUB | 1,364 | 32,768 | 34,132 |
| All five | 6,820 | 114,688 | 121,508 |

Each step covers four phases, four partial operand pairs and `4^5`
assignments of complete operand pairs. ADD and SUB include two incoming
states. **121,508 counts verifier rows.** Different assignments sometimes
produce the same visible tokens. For instance, AND with a zero partial B
gives a zero result for either partial A. The repeated cases preserve
coverage. Their counts do not measure error probabilities on random inputs.

## Reproduce the result

Run `make check-full` from the repository root. Inspect these files
under `build/development/`.

| File | Model and verifier |
| --- | --- |
| `certificate-native.txt` | ReLU, native wide integers |
| `certificate-portable.txt` | ReLU, portable two-limb arithmetic |
| `certificate-gelu.txt` | GELU, [original readout verifier](../experiments/mutations/readout/bitgpt_verify.c) |
| `certificate-gelu-portable.txt` | GELU, portable; optional `make prove-gelu-portable`, not part of `make check-full` |

Each must show the five operations above with zero failures and finish
with the certificate verdict. The two ReLU runs share the forward pass
and differ in their wide-integer backends. The guarantee relies on the
implementation, induction argument and specified arithmetic. This is a
computer-assisted check without an external proof assistant. The
certificate reports failures only and does not print decision margins.
[Hardware measurements](../ports/fpga/F7_SILICON.md) have separate limits.
