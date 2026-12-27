# Architecture, oracle call sites, and F2 measurements

What the hardware must execute, where each rule comes from in the pinned
oracle, and how many cycles the result plausibly costs. Sizes and lifetimes
are in `MEMORY.md`. Numeric rules are in `docs/ORACLE_SEMANTICS.md`. The
attached board is in `BOARD.md`.

The call-site census is the F0 source analysis. F2 replaces its primitive
latency assumptions with directed RTL measurements and adds real synthesis and
P&R results; `F2_FIT.md` is the concise evidence summary. Whole-token timing
was a stated projection until F5 built the token and run sequencers and F6 put
the protocol layer on top of them: a whole token is a measured 827,479 to
1,426,355 engine cycles and a complete operation 33,553,066 (width 8) to
273,067,592 (width 64) protocol cycles over the gated transcript
(`F5_TOKEN.md`, `F6_PROTOCOL.md`). The projections below are kept as the record
of what was assumed before that, and are marked where measurement replaced
them.

## Executed shape

One operation is a stream of `1 + 3n` tokens for width `n`:

```text
[OP]  a0 b0 r0  a1 b1 r1  ...  a(n-1) b(n-1) r(n-1)
```

Each token runs the whole network. After every B token the controller compares
`logits[BIT1] > logits[BIT0]`, emits that bit, and feeds it back as the next R
token. `run_op` at `bitgpt_model.h:129` is the normative loop.

Per token, `forward_token` runs three loop iterations over three layers, then a
final norm and head. Within an iteration:

```text
LN1 -> BitLinear QKV -> write ring/OP -> attention (2 heads)
    -> BitLinear PROJ -> residual
LN2 -> BitLinear FC1 -> ReLU -> BitLinear FC2 -> residual
```

`M_LOOP == M_L == 3`, so `l = it % M_L` is the identity for this model. Compute
the modulo anyway; hardwiring it forecloses looped variants.

## Oracle call sites

Every arithmetic rule the RTL must reproduce, with its source line. Line
numbers refer to the pinned files and are stable while `ORACLE.sha256` holds.

| Operation | Site | Note |
| --- | --- | --- |
| Embedding sum | `bitgpt_model.h:80` | three lookups added; `M_OP_BCAST=0` drops the fourth |
| LN 128-bit sum | `:26` | `fp_w_add` per element |
| LN mean | `:27` | `fp_w_divs` by `n`, truncate toward zero |
| LN centering | `:29` | 64-bit subtract, then unshifted `fp_w_muls(d,d)` |
| LN variance | `:30` | `fp_w_divs`, `fp_w_asr` by 48, then `fp_w_to_i64` — **low 64 bits of the wide quotient; wraps**, from a single element near `2^58` (about 1,040 real); recipe and threshold in `docs/ORACLE_SEMANTICS.md` |
| LN inverse sqrt | `:31` | `fp_inv_sqrt(var + EPS)`; the add is a **wrapping 64-bit add**, and a wrapped-nonpositive argument returns zero and zeroes the vector — the defined answer, `PROTOCOL.md`'s `LN_DEGENERATE` |
| LN normalize | `:33` | `fp_mul(x[i]-mean, inv)` |
| LN gain and bias | `:34` | only when `g` is non-NULL |
| Round to int | `:39` | half away from zero, both signs, **except at the int64 extremes, where the add wraps and the sign flips** |
| BitLinear norm | `:46` | LayerNorm with no gain, no bias |
| amax | `:48` | floored by `AMAX_MIN`; `fp_abs` **wraps** at `INT64_MIN` and must not saturate, so an `INT64_MIN` element is silently excluded by the `>` scan |
| Quant scale `s` | `:49` | `fp_div(127 << 48, amax)`, **low 64 bits of the quotient; wraps, and reaches exactly zero at nine values of `amax` at or above `AMAX_MIN` — every divisor of `127 * 2^32`, tabulated in `docs/ORACLE_SEMANTICS.md`** |
| Quantize | `:51` | `fp_mul` then round to int |
| int8 clamp | `:52-53` | to `[-128, +127]` |
| Output scale | `:56` | `fp_div(beta, s)` |
| Ternary accumulate | `:60` | exact `int32`, no saturation |
| BitLinear output | `:61` | `fp_w_muls(acc, scale)`, low 64 bits, **no shift**, plus bias |
| Ring write | `:87` | slot `t % M_W`, every token |
| OP K/V write | `:88` | token 0 only |
| Key-set membership | `:89-95` | `j0`, `use_op`, `nk`; see `docs/ORACLE_SEMANTICS.md` |
| Q/K dot | `:98` | sum of individually rounded `fp_mul` |
| Attention scale | `:99` | `fp_mul(dot, ATTN_SCALE)` |
| Score max | `:100` | exact signed compare |
| Softmax exp and sum | `:103` | `fp_safe_exp(sc[n] - mx)` |
| Probability and weighting | `:106` | `fp_div(sc[n], sum)` then `fp_mul` per value element |
| Residual adds | `:111`, `:120` | plain 64-bit wrapping add |
| ReLU | `:115` | `x > 0 ? x : 0` |
| Decision | `:136` | strict greater-than; tie yields 0 |
| `ATTN_SCALE` | `:157` | `fp_inv_sqrt(fp_from_int(16))`, exactly `2^46` |
| `EPS`, `AMAX_MIN` | `:158-159` | both `2^48 / 100000 = 2,814,749,767` |
| Inverse sqrt body | `fp_math.h:658-707` | `x <= 0` guard at `:659`, then 8 iterations, 3 wide multiplies each |
| Exponential body | `fp_math.h:714-732` | 14 squarings; negative path adds one `fp_div` |
| Safe exp clamp | `fp_math.h:739-744` | plus or minus 10; see errata E-001 |

## Executed and unused arithmetic

The selected model defines `M_ACT_RELU`, so the GELU branch and its constants
are not part of the executed forward path. CORDIC trigonometry, sigmoid, SiLU,
PRNG and decimal printing also need no inference RTL implementation.

The nonlinear surface is `fp_inv_sqrt` and `fp_safe_exp`. `fp_exp` is part of
the latter's implementation: its negative branch uses a reciprocal. Arguments
below −10 return zero early; arguments above +10 are clamped. A softmax group's
argmax subtracts to zero and requires no reciprocal. Signed subtraction can
also wrap, so the exponential branch count depends on actual data.

## Per-token operation census

This is the literal steady-state call-site census at `t >= 6`, with seven
visible keys. Tokens 0–5 use `nk=t+1` and are cheaper. There are 20 LayerNorm
calls: seven with affine gain/bias and 13 without; their input lengths sum to
928 because three FC2 input norms have length 128.

| Operation | Per token | Derivation |
| --- | --- | --- |
| Ternary MAC | 37,408 | every ternary weight used exactly once |
| `fp_mul`, non-exp | 3,242 | 928 LN normalize + 224 LN gain + 704 quantize + 672 Q/K + 42 scale + 672 value weighting |
| `fp_mul`, inside exp | 588 | 42 exponentials x 14 squarings |
| `fp_w_muls` | 1,809 | 928 LN variance + 881 BitLinear outputs |
| `fp_div` | 734 | 26 BitLinear + 672 attention probability + up to 36 exp reciprocals |
| `fp_w_divs` | 40 | 2 per LayerNorm |
| `fp_inv_sqrt` | 20 | 1 per LayerNorm |
| `fp_safe_exp` | 42 | `nk` x 2 heads x 3 iterations |
| 128-bit adds | 1,856 | 2 passes x 928 LayerNorm elements |
| 64-bit add, compare, clamp, round | 9,298 | itemized below |

These are call-site counts under the stated data assumptions, not exact
dynamic costs. The exponential multiply row assumes no early return, the
division row includes up to 36 exponential reciprocals, and absolute-value
accounting charges the negative branch. Replacement shifts and bias operations
still cost cycles even when an optimization removes a general primitive.

The scalar-operation row counts 64-bit adds, subtracts, comparisons, clamps,
absolute values and the addition inside rounding. It excludes work already
charged to the other rows:

| Source | Adds and subtracts | Compares, clamps, absolute values | Derivation |
| --- | --- | --- | --- |
| LayerNorm | 2,100 | 0 | 7 calls with gain and bias at `3n+1`, 10 without at `2n+1` with `n=32`, 3 without at `n=128` |
| BitLinear, outside its LayerNorm | 1,568 | 3,520 | `6*in` per call over 704 input elements, plus 864 bias adds |
| Attention | 1,428 | 42 | `nk*35` per head, 2 heads, 3 iterations, at `nk=7` |
| Residual | 192 | 0 | two `x[i] += y[i]` per iteration |
| ReLU | 0 | 384 | `4*M_D` compares per iteration |
| Embedding sum | 64 | 0 | three tables summed into `M_D` elements |
| **total** | **5,352** | **3,946** | **9,298** |

BitLinear's input scan, rounding and clamps account for much of that scalar
work. The shared Q16.48 arithmetic path remains a substantial cost even though
the weight matrices are ternary. The 672 literal attention probability
divisions repeat each of seven probabilities across 16 value coordinates,
two heads and three layers.

## Bit-exact optimizations

The following transformations preserve the oracle's arithmetic for this
profile. Their numerical argument is separate from testing the RTL that
implements them; removing a primitive call is not itself a measured speedup.

| ID | Change | Saves per token | Why it is exact |
| --- | --- | --- | --- |
| O1 | Hoist `fp_div(sc[n], sum)` out of the `d` loop | 630 divisions | deterministic function of unchanged inputs |
| O2 | Replace `fp_w_divs` by `n` with bias-and-shift | 40 divisions | `n` is 32 or 128; `(x + (x<0 ? n-1 : 0)) >> log2(n)` equals truncation toward zero |
| O4 | Replace `fp_mul(dot, ATTN_SCALE)` with an arithmetic shift right by 2 | 42 multiplies | `ATTN_SCALE` is exactly `2^46`, so `(a * 2^46) >> 48` is `a >> 2` |

O2 requires power-of-two LayerNorm lengths. Unsupported dimensions must be
rejected or use general division; they must not silently acquire different
rounding. O4 relies on the exact `ATTN_SCALE=2^46` identity, not an approximation.

A separate optimized-inference profile may omit the final norm/head after OP,
A and R tokens. The omitted count is `1+2*n` out of `1+3*n` tokens, approaching
two thirds, not three quarters. The supplied full-forward token test compares
the head after every token; its stronger comparison must not be silently
replaced with the optimized profile. See [F5_TOKEN.md](F5_TOKEN.md).

## Measured timing and resource limits

The early 24-cycle multiply and 128-cycle division assumptions are not valid
latency measurements. [F2_FIT.md](F2_FIT.md) gives directed lane measurements:
140 cycles for a Q16.48 multiply, 130 for a full product, 7,602 for the
directed fixed-point divide and 5,586 for the directed wide divide. Nonlinear
latencies are data-dependent; these rows are not worst-case bounds.

The cumulative engine's reference full-token span is 827,479–1,426,355 cycles.
The protocol transcript measures 33,553,066 / 67,762,474 / 273,067,592 cycles
for its width-8 / width-16 / width-64 runs. At 50 MHz those are approximately
0.67 / 1.36 / 5.46 seconds. The device handshake adds two cycles to the
engine count. Use these measured interfaces, not a sum of directed primitive
minima, when reasoning about host timeouts.

The optimized census is useful for comparing exact operation schedules, but
is not a throughput guarantee. A stream of width n has `1 + 3*n` tokens and
last token index `3*n`. The host budget is
`max(2000, 200 + 171 * width)` milliseconds; see [PROTOCOL.md](PROTOCOL.md).
Use compiled simulation for full streams. A reduced UART divisor is a
development convenience, not release evidence.

The UP5K memory/arithmetic probe routes at 2,816/5,280 LCs, with 28/30 EBRs,
4/4 SPRAMs and one DSP. The separate MODEL_END path routes at 1,748 LCs and
one EBR. Their arithmetic sum is not a combined fit; addressing, control,
arbitration, packing and routing must be measured in the integrated design.
Full UP5K inference fit remains unestablished.

The complete ECP5 protocol top has a reference route of 14,823/24,288
`TRELLIS_COMB`, 6,343 `TRELLIS_FF`, 35/56 EBRs and one DSP at 54.90 MHz
against 50 MHz. These are different resource units from UP5K LCs, and no
cross-part cell ratio is meaningful. See [F6_PROTOCOL.md](F6_PROTOCOL.md).

The register ledger in [MEMORY.md](MEMORY.md) is byte-rounded logical state,
not a flop lower bound: sub-byte fields, address widths, mutually exclusive
lifetimes and memory placement prevent a direct bytes-times-eight conversion.
Neither additional functionality nor fewer source operations alone predicts
area. Only synthesis and routing of the actual implementation do that.

All resource and timing figures here are reference measurements. See
[EVIDENCE.md](EVIDENCE.md) for reproduction commands.

## F3/F4/F5 engine command interface

F3 instantiates the datapath sketch's first stage as `rtl/bitgpt_engine.sv`
(`F3_ENGINE.md`), F4 adds the BitLinear matvec unit to it (`F4_MATVEC.md`) and
F5 the attention unit, the embedding and the token/run sequencer that wraps
the command port (`F5_TOKEN.md`): arenas A (512 x 64), N (128 x 64), Q (128 x
8) and S (64 x 64), the footprint port to the 5,120 x 64 memory addressed by
payload word, the F2 lane, a LayerNorm unit, a quantizer unit, the round/clamp
function and the matvec unit around the F2 ternary accumulator behind one
command port. The command kinds are 1 `LANE`, 2 `ROUND`, 3 `LAYERNORM`, 4
`QUANTIZE`, 5 `MATVEC` and, since F5, 6 `ATTENTION`, 7 `EMBED`, 8 `TOKEN` and
9 `RUN`; the fault codes 1 lane internal error, 2 divide by zero, 3 shape, 4
invalid ternary weight code, 5 footprint bounds and 6 unknown command; a debug
port reaches every memory while the engine is idle. The LayerNorm unit
realises O2 (bias-and-shift for the two truncating divisions by `n`) and the
quantizer realises the `AMAX_MIN` floor and the `s == 0` fault exactly as this
document and `docs/ORACLE_SEMANTICS.md` state them; the ECP5 route needed
three registers between carry chains and none of them changes a value. The
matvec unit reads each packed weight row from the footprint by word, streams
its codes through the pinned ternary accumulator (`11` faults, as `IMAGE.md`
requires), takes the low 64 bits of accumulator × scale and applies the bias,
ReLU or the residual add in the order `forward_token()` imposes; it needed no
timing fix. F5 (`F5_TOKEN.md`) adds the attention unit — every arithmetic step
a lane request, the scores, exponentials and probabilities in arena S, the K/V
ring stores the engine's only footprint writes outside the debug port — the
embedding unit, and the sequencer whose `TOKEN` and `RUN` commands are
microprograms of the other kinds in the order `forward_token()` and `run_op()`
impose, with the head folded into a checksum after every token; F5's one
timing fix is a register on the engine's lane-request mux, which changes no
value.
