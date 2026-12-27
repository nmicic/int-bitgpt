# Int-BitGPT ReLU reference specification

This document covers the default C and FPGA profile. The
[GELU experiment checkpoint](models/README.md) has its own weights,
activation function, fingerprint and [source hashes](experiments/MANIFEST.sha256).

## Identity

The canonical bootstrap profile is `int-bitgpt-alu-d32-relu-s1337-v1`. Its
model header, architecture values, fingerprint, and expected verdict are pinned
in `models/manifest.json`: d_model 32, 3 layers, 2 heads, a 6-token local
window, significance modulus 4, ReLU, a 17-token vocabulary, 39,584 parameters
of which 37,408 are ternary weights, Q16.48 reference arithmetic, model
fingerprint `85a1925897161e9b` and battery hash `67075bf733e8e838`.

Int-BitGPT is independently defined here. It is conceptually related to ternary
BitLinear/BitNet work, but this oracle, bit-stream protocol, recurrent result
feedback, and proof obligation define this project.

## Where each definition lives

This specification is an index. Nothing below restates a rule that a pinned
source file or a normative document already fixes; it says where that rule is
and what depends on it. Where any two disagree, the **executed behavior of the
byte-pinned source is normative**, and `ORACLE_ERRATA.md` records the known
documentation-only discrepancies.

### Model constants and vocabulary

| Definition | Where |
| --- | --- |
| Architecture constants `M_D`, `M_L`, `M_H`, `M_LOOP`, `M_W`, `M_VOCAB`, `M_NSIG`, `M_QMAX`, `M_ACT_RELU`, `M_OP_BCAST` | `models/alu_d32_relu_s1337.h`, `#define`s at the top of the file |
| Certified operation set and its model token IDs, `M_OP_IDS = {4, 5, 6, 10, 11}` with `M_OP_NAMES = {and, or, xor, add, sub}` | `models/alu_d32_relu_s1337.h`, symbols `M_OP_IDS` and `M_OP_NAMES` |
| Bit tokens `BIT0 = 1`, `BIT1 = 2` | `include/bitgpt_model.h`, `#define BIT0` / `#define BIT1` |
| Segment IDs `SEG_OP = 0`, `SEG_A = 1`, `SEG_B = 2`, `SEG_R = 4` | `include/bitgpt_model.h`, `#define SEG_*` |
| Significance phase `sig_of(i) = i % M_SIG_MOD`, and `M_SIG_NONE` for the OP token | `include/bitgpt_model.h`, `sig_of()`; `docs/ORACLE_SEMANTICS.md`, same section |
| Which of these a controller may not assume, and why | `docs/ORACLE_SEMANTICS.md`, "Selected model constants that affect control" |
| The profile as data, including the parameter and ternary counts | `models/manifest.json`; `tools/count_params.py` re-derives both from the header |

Two of those are traps. The segment IDs are **not contiguous**: index 3 exists
in `seg_emb` and the stream never addresses it, so a controller that assumes
0-3 reads the wrong result embedding and is nonconforming. The OP token uses
`sig_emb[M_SIG_NONE]` rather than significance phase zero.

### The stream

One operation token is followed by triples of A bit, B bit, and predicted
result bit:

```text
OP, a[0], b[0], r[0], a[1], b[1], r[1], ...
```

Bits are least-significant first. Each predicted result bit is fed back into
the model before the next significance position. Arithmetic results wrap to the
requested width.

| Definition | Where |
| --- | --- |
| The stream itself, and the **token index rule**: the OP token is index 0, then `1 + 3i`, `2 + 3i`, `3 + 3i` carry `a[i]`, `b[i]`, `r[i]` | `include/bitgpt_model.h`, `run_op()` |
| The decision rule `logit[BIT1] > logit[BIT0]`, a tie selecting zero | `include/bitgpt_model.h`, inside `run_op()`; restated in `docs/ORACLE_SEMANTICS.md` |
| Reference truth for each operation, including the width mask | `include/bitgpt_model.h`, `truth()` |
| Wire encoding of operations, disjoint from `M_OP_IDS` by construction, and the width rules | `ports/fpga/PROTOCOL.md` §5, "Operation and width encoding" |

### Arithmetic

Persistent values and nonlinear arithmetic use signed Q16.48 `fixed_t`:
two's-complement int64 with 48 fractional bits. Q16.48 is the oracle format,
not a permanent requirement for every target; a narrower implementation is a
distinct conformance profile and is accepted only after its arithmetic rules
are explicit and its full task certificate passes.

| Definition | Where |
| --- | --- |
| `fixed_t`, `FP_PRECISION = 48`, `FP_ONE` | `include/fp_math.h` |
| Multiplication and its rounding point | `include/fp_math.h`, `fp_mul()`; `docs/ORACLE_SEMANTICS.md`, "Multiplication" |
| Division, and why reciprocal-then-multiply is not a substitute | `include/fp_math.h`, `fp_div()`; `docs/ORACLE_SEMANTICS.md`, "Division" |
| Inverse square root, used for `ATTN_SCALE` | `include/fp_math.h`, `fp_inv_sqrt()`; `docs/ORACLE_SEMANTICS.md`, "Inverse square root" |
| Safe exponential and its ±10 clamp | `include/fp_math.h`, `fp_safe_exp()`; `docs/ORACLE_SEMANTICS.md`, "Safe exponential"; `ORACLE_ERRATA.md` E-001 |
| Constants `ATTN_SCALE`, `EPS`, `AMAX_MIN`, `GELU_C1`, `GELU_C2` | `include/bitgpt_model.h`, `model_init_constants()` |

`fp_div` is a true limb-serial signed division. Substituting
reciprocal-then-multiply moves the intermediate rounding point and changes the
result, so it is forbidden. `fp_safe_exp` clamps values above +10 to +10,
returns zero below -10, and evaluates on the closed interval otherwise; the
overview comment near the top of `include/fp_math.h` says `[-50,30]` and is
wrong, which is erratum E-001.

### The forward pass

| Definition | Where |
| --- | --- |
| **LayerNorm recipe** | `include/bitgpt_model.h`, `layernorm()`; `docs/ORACLE_SEMANTICS.md`, "LayerNorm" |
| **BitLinear scale**, its seven steps and where they wrap | `include/bitgpt_model.h`, `bitlinear()`; `docs/ORACLE_SEMANTICS.md`, "BitLinear semantics" and its "Step 3" subsection |
| Rounding of a Q16.48 value to an integer | `include/bitgpt_model.h`, `round_to_int()` |
| Attention geometry and the attended key set | `include/bitgpt_model.h`, `forward_token()` — `j0`, `use_op`, `nk`; `docs/ORACLE_SEMANTICS.md`, "Attended key-set membership" |
| Ring-buffer state and its lifetime | `include/bitgpt_model.h`, `kring`/`vring`/`kop`/`vop`; `docs/ORACLE_SEMANTICS.md`, "Ring-buffer state" |
| The whole token, in order | `include/bitgpt_model.h`, `forward_token()` |
| Ternary weights, int8 activations, int32 accumulation, soft attention, ReLU MLP | as above, `bitlinear()` and `forward_token()` |

The BitLinear scale is where ports diverge most easily. `abs` wraps at
`INT64_MIN` rather than saturating, so that element is silently excluded from
the `amax` scan; `s = fp_div(M_QMAX * FP_ONE, amax)` keeps only the low 64
bits and wraps for small `amax`; the rounding in step 3 wraps and the sign
flips near the int64 extremes; and the final product wraps rather than
saturating. `docs/ORACLE_SEMANTICS.md` gives each step and the directed vector
each one requires.

### The port

| Definition | Where |
| --- | --- |
| FPGA implementation and conformance requirements | `ports/fpga/PORTING_GUIDE.md` |
| What a port must reproduce bit-for-bit | `docs/ORACLE_SEMANTICS.md`, "Audited `int-llm-verilog` donor differences", "Vector-production requirements" |
| The host wire protocol, version 1.0 | `ports/fpga/PROTOCOL.md`, sections 1 to 13 |
| The packed model image: format, header, sections, encodings and published identity | `ports/fpga/IMAGE.md` |
| How the port was built and what to do differently when adding to it | `ports/fpga/PORTING_GUIDE.md` |
| What the gates assert and what they do not | `ports/fpga/EVIDENCE.md` |

## The certification chain

Each link is checkable by a command, and each depends only on the ones above
it.

1. **The source is byte-pinned.** `ORACLE.sha256` names five files —
   `src/bitgpt_int.c`, `src/bitgpt_verify.c`, `include/bitgpt_model.h`,
   `include/fp_math.h`, `models/alu_d32_relu_s1337.h` — and
   `tools/check_oracle_hashes.py` verifies them. `make manifest` runs it.
2. **The profile is pinned to that source.** `models/manifest.json` records the
   artifact and its SHA-256 alongside the architecture, the parameter counts
   and the expected verdict. `make params-check` re-derives the counts from the
   header itself and fails on any disagreement.
3. **The behavior is reproducible.** `make battery` runs the 100-trial battery
   natively and portably, requires the two to be identical, and requires the
   golden hash `67075bf733e8e838`.
4. **The task is proven.** `make prove` and `make prove-portable` run the
   induction certificate and require the fingerprint `85a1925897161e9b` and
   the verdict. `make check` is steps 1 to 3 and `make prove`. Only
   `make check-full` adds the portable ReLU certificate (`prove-portable`),
   the original GELU certificate and both experiment demonstrations.
5. **The model image is identical to the source.** `make image` packs it and
   `make image-check` asserts the tracked identity — length, header, hashes,
   the round trip, and that two independent packs are byte-identical.
6. **The hardware port is bound to all of the above.** Three gates and three
   tamper harnesses bind every published resource, timing, vector and cycle
   number to the commit, the tree state, the pinned inputs and the pinned
   toolchain. `ports/fpga/EVIDENCE.md` is the description; `make f2-gate`,
   `make f2-gate-ecp5`, `make f6-gate`, `make f2-tamper`,
   `make f2-tamper-ecp5` and `make f6-tamper` are the commands.
7. **Silicon, where it has been reached.** `make f7-silicon` drives the real
   board over the real wire; `ports/fpga/F7_SILICON.md` states exactly how far
   that goes and how far it does not.

## Certificate boundary

The local attention geometry bounds the receptive field. The verifier checks
every reachable base context and every reachable induction-step context for
each significance phase. Zero failures establishes valid-stream task
correctness for all widths. It does not claim byte-identical internal logits
for transformed or reduced-precision implementations.

## Target conformance

A host, MCU, simulator, RTL, or physical FPGA target may claim the canonical
profile only when it binds itself to the model artifact hash and reproduces:

1. the model fingerprint `85a1925897161e9b`;
2. the battery hash `67075bf733e8e838` for the pinned battery;
3. target-appropriate directed vectors, including carry and borrow chains;
4. the exact rounding, overflow, division, and comparison rules it uses.

`docs/ORACLE_SEMANTICS.md`'s vector-production requirements say what "directed"
has to mean in practice, and the FPGA port's 1,894 vectors are the worked
example.
