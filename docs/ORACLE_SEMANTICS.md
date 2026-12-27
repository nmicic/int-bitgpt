# FPGA oracle semantics and donor deltas

This is the tracked numeric contract for the first Int-BitGPT FPGA profile.
It records behavior that RTL must reproduce and prevents similarly named
`int-llm-verilog` blocks from being mistaken for drop-in equivalents.

Normative sources are the byte-pinned C implementation and selected model.
`ORACLE_ERRATA.md` records stale comments that must not guide hardware.
Every rule below still requires C-generated vectors before RTL acceptance.

## Selected model constants that affect control

The canonical model defines:

- `M_D=32`, `M_L=3`, `M_LOOP=3`, `M_H=2`, `M_W=6`;
- `M_SIG_MOD=4`, `M_SIG_NONE=4`;
- `SEG_OP=0`, `SEG_A=1`, `SEG_B=2`, `SEG_R=4`;
- segment index 3 exists in `seg_emb` but is unused by the stream;
- the OP token uses `sig_emb[M_SIG_NONE]`, not significance phase zero;
- `M_OP_BCAST=0`: continued OP visibility comes from attention, not by adding
  the OP embedding to every token;
- the result decision is strict `logit[BIT1] > logit[BIT0]`; a tie is zero.

A controller that assumes contiguous segment IDs 0–3 will silently read the
wrong result embedding and is nonconforming.

## Fixed-point arithmetic

`fixed_t` is signed two's-complement int64 with 48 fractional bits.
The reference host build pins `-fwrapv`; wide helpers define their own
modulo-2^128 behavior. RTL storage and additions therefore wrap at their
declared widths unless the oracle explicitly clamps or saturates.

### Multiplication

`fp_mul(a,b)` forms the signed 128-bit product and takes an arithmetic right
shift by 48. This is not truncation toward zero for negative discarded
fractions. Preserve the low 64 result bits after the shift.

### Division

`fp_div(a,b)` computes `trunc_toward_zero((a * 2^48) / b)` using signed
division. Two of its properties are separate and must not be merged.

**Divisors on the valid path are nonzero.** `amax` is floored by `AMAX_MIN`,
and softmax sums positive exponentials. Division by zero is outside the
arithmetic contract; development hardware must reject it or return an explicit
error rather than certify an arbitrary numeric value.

**The quotient is not protected, and it wraps.** `fp_div` at
`fp_math.h:508-524` builds a 128-bit numerator and returns
`(fixed_t)fp_w_to_i64(fp_w_divs(...))` — the **low 64 bits** of a quotient that
is computed at 128-bit width. Nothing checks whether the quotient fits.

An earlier version of this section concluded from the `AMAX_MIN` floor that
"BitLinear's `s` is therefore nonzero for valid model state." **That inference is
false**, and the arithmetic says so exactly. With `s = fp_div(127 * FP_ONE,
amax)` the true quotient is `127 * 2^96 / amax`, so:

| Condition on `amax` | True quotient | Returned `s` |
| --- | --- | --- |
| `> 127 * 2^33 = 1,090,921,693,184` | below `2^63` | correct |
| `= 127 * 2^33` exactly | exactly `2^63` | `INT64_MIN`, **negative** |
| in `[AMAX_MIN, 127 * 2^33)` | above `2^63` | wrapped, sign arbitrary |
| divides `127 * 2^32` — **nine values**, listed below | an exact multiple of `2^64` | **exactly `0`** |

The boundary is strict: `2^63` is one above `INT64_MAX`. `s` falls as `amax`
rises, so the correct-`s` set is upward-closed and has no largest member; what
it has is a smallest one, `127 * 2^33 + 1`. `127 * 2^33` itself produces exactly
`2^63` and is already outside the range.

`AMAX_MIN = FP_ONE/100000 = 2,814,749,767` is roughly **388 times too small** to
be the guard this was read as: at the floor itself the true quotient is about
`2^71.6`, overflowing by more than eight bits, and the `s` it returns is
`-3,936,145,938,990,613,499`. The floor keeps the *divisor* off zero. It does
not keep the *quotient* in range. Step 6 then computes `scale = fp_div(beta, s)`,
so a zero `s` is a division by zero one step later.

**`s == 0` is not a single point.** `s` is zero whenever
`floor(127 * 2^96 / amax)` is an exact multiple of `2^64`, which holds for every
`amax` that divides `127 * 2^32`. Nine such divisors are at or above `AMAX_MIN`
— an exhaustive enumeration, since `amax >= AMAX_MIN` bounds the multiplier at
193 and every candidate interval in that range was scanned:

| `amax` | form | multiple of `AMAX_MIN` | Q16.48 value |
| --- | --- | --- | --- |
| `4,261,412,864` | `127 * 2^25` | 1.514 | `1.5140e-5` |
| `4,294,967,296` | `2^32` — *not* of the form `127 * 2^k` | 1.526 | `1.5259e-5` |
| `8,522,825,728` | `127 * 2^26` | 3.028 | `3.0279e-5` |
| `17,045,651,456` | `127 * 2^27` | 6.056 | `6.0558e-5` |
| `34,091,302,912` | `127 * 2^28` | 12.112 | `1.2112e-4` |
| `68,182,605,824` | `127 * 2^29` | 24.223 | `2.4223e-4` |
| `136,365,211,648` | `127 * 2^30` | 48.447 | `4.8447e-4` |
| `272,730,423,296` | `127 * 2^31` | 96.893 | `9.6893e-4` |
| `545,460,846,592` | `127 * 2^32` | 193.787 | `1.9379e-3` |

An earlier version of this section named only the last row and called it *the*
point at which the quotient reaches zero. That was wrong in a way that matters:
the zeros span **1.51 to 193.79 times the floor**, not one location 194 times
above it, and `2^32` is not even of the form the pattern suggests.

In Q16.48 terms the quotient is exact only when the largest `|xn[i]|` exceeds
`127/2^15 = 0.0038757`. LayerNorm output on this model should sit orders of
magnitude above the whole zero band, so the region is very likely unreachable —
but "should" and "very likely" are not the standard this document holds
elsewhere, and nothing in the source establishes it. **The `s == 0` fault
boundary is retained for that reason**, and F3 must either exhibit a bound on
LayerNorm output magnitude from real model traces or supply directed vectors at
**all nine** values above. One vector at `127 * 2^32` does not discharge the
obligation: RTL that hardwires only that historically named point to zero would
pass it while failing the other eight, and RTL that computes the quotient wider
than 64 bits diverges at all nine, that vector included — the wide quotient
there is exactly `2^64`, whose low 64 bits are the zero the oracle keeps.

RTL that computes this quotient at a width wider than 64 bits, or that
saturates it, diverges from the oracle wherever the region is entered. As with
`fp_abs` and `round_to_int` below, the natural hardware choice is the wrong one.

Do not replace general division with reciprocal followed by multiplication:
the intermediate rounding point changes the result.

### LayerNorm

For a vector of length `n`:

1. accumulate the signed Q16.48 elements in a signed 128-bit sum;
2. compute mean by signed division by `n`, truncating toward zero;
3. subtract the mean in signed 64-bit storage;
4. accumulate each unshifted Q32.96 square in a 128-bit sum;
5. divide the square sum by `n`, arithmetic-shift right by 48, then keep the
   **low 64 bits** — `fp_w_to_i64` at `bitgpt_model.h:30` narrows the wide
   quotient, and the narrowing wraps: a single element at or above
   `292,842,355,012,640,566` (about `2^58.02`, or 1,040 in real units, the other
   31 elements zero) pushes the wide value past `2^63` and stores a negative
   `var`;
6. add `EPS=FP_ONE/100000=2,814,749,767` as a plain wrapping 64-bit add — one
   below that element threshold, step 5 stays positive but `var + EPS` wraps on
   its own;
7. apply the canonical inverse square root and optional learned gain/bias. A
   nonpositive `var + EPS` from either wrap makes `fp_inv_sqrt` return zero and
   zeroes the normalized vector — the defined oracle answer, not a fault;
   `PROTOCOL.md`'s `LN_DEGENERATE` bit reports it without changing it.

`n` is not always 32. BitLinear normalization also sees length 128 on the
FC2 input. Although 32 and 128 are powers of two, arithmetic right shift is
not a replacement for truncation-toward-zero division of a negative mean.

This is LayerNorm with biased variance, not the donor scheduler's RMSNorm.

Steps 1 and 4 also wrap, modulo `2^128`, at magnitudes far beyond any real
trace. F3's directed vectors must cover the two 64-bit boundaries separately:
one vector whose step-5 narrowing wraps, and one at the threshold's near side
whose step-5 result stays positive while step 6 alone wraps. `PROTOCOL.md`'s
`ERR` detail subsection walks all three boundaries.

### Inverse square root

The oracle returns zero for nonpositive input, range-reduces into [1,4), runs
eight integer Newton iterations, floors intermediate fixed-point products by
arithmetic shift, and saturates scale-up overflow at `INT64_MAX`.

The donor inference engine has a related implementation, but parity must cover
normalization boundaries, tiny positive inputs, the `y<=0 -> 1` escape, and
the saturation path before reuse.

### Safe exponential

The executed clamp is ±10, not the stale `[-50,30]` overview comment:

- above +10: evaluate at +10;
- below -10: return zero;
- otherwise: use 14 dyadic squarings, with canonical `fp_mul` at every step;
- negative inputs evaluate the positive exponential and use general
  `fp_div(FP_ONE, positive)`.

The donor safe-exponential datapath is structurally close, but still requires
bit-equality vectors at the clamps and across real observed attention scores.

## BitLinear semantics

BitLinear first applies the no-gain/no-bias LayerNorm above. Then:

1. `amax=max(AMAX_MIN, abs(xn[i]))`, where
   `AMAX_MIN=2,814,749,767`;
2. `s=fp_div(127*FP_ONE, amax)`, keeping only the low 64 bits of the quotient,
   which wraps for small `amax`; see the division section above;
3. each `fp_mul(xn[i],s)` is rounded half away from zero to an integer, except
   near the int64 extremes, where the rounding add wraps and the sign flips;
   see the subsection below;
4. the integer is clamped to signed int8 range [-128,+127];
5. ternary products accumulate exactly in signed int32;
6. `scale=fp_div(beta,s)`;
7. output is the low 64 bits of `int32_acc * Q16.48_scale`, plus bias.

Step 7 has no right shift: the accumulator is an integer, not Q16.48. The
output wraps; it does not saturate.

Step 1's `abs` **wraps at `INT64_MIN` and must not saturate.** `fp_abs` is
`a >= 0 ? a : -a` at `fp_math.h:526-528`, and `-INT64_MIN` is not representable,
so the negation wraps and `fp_abs(INT64_MIN)` returns `INT64_MIN` — a negative
value. The `amax` scan at `bitgpt_model.h:48` compares with `>`, so that element
never becomes the maximum and is silently excluded from the quantization scale.

RTL that saturates to `INT64_MAX` instead, which is the natural hardware choice
and what most fixed-point libraries do, would make that element the maximum and
change `s` for the whole row, changing every quantized value and the output. This
is a divergence that no ordinary test vector reaches and that a reasonable
implementer would introduce on purpose. **F3 must pin it with a directed vector**
driving `xn[i] = INT64_MIN` through the `amax` scan and asserting the resulting
`s`. The reachability of `INT64_MIN` on this path is not established either way;
the vector is required regardless, because the cost of the test is small and the
cost of the divergence is a wrong result that parity testing on random operands
would not find.

### Step 3 rounding wraps at the extremes, and the sign flips

`round_to_int` at `bitgpt_model.h:38-39` is

```c
return v >= 0 ? (int)((v + FP_HALF) >> FP_PRECISION)
              : -(int)((-v + FP_HALF) >> FP_PRECISION);
```

This is round-half-away-from-zero only where **that branch's own intermediate**
does not overflow — `v + FP_HALF` for `v >= 0`, but `-v + FP_HALF` for `v < 0`.
The two are different expressions, and an earlier version of this line named
only the first. Naming only the first asserts the negative branch is always
correct, which is false: at `v = INT64_MIN + 1` the quantity `v + FP_HALF` does
not overflow, yet `-v + FP_HALF` does, and `round_to_int` returns `+32768` where
half-away-from-zero gives `-32768`.

The condition is therefore symmetric: the result is correct exactly where
`|v| < 2^63 - 2^47 = 9,223,231,299,366,420,480`. Under the pinned `-fwrapv` the
intermediate wraps rather than saturating, and the wrap crosses zero:

| `v` | Intermediate | `round_to_int` | After the step-4 clamp |
| --- | --- | --- | --- |
| `>= 2^63 - 2^47`, i.e. any of `140,737,488,355,328` values up to `INT64_MAX` | `v + 2^47` wraps negative | `-32768` | **`-128`** |
| `<= -(2^63 - 2^47)`, i.e. any of `140,737,488,355,329` values down to `INT64_MIN` | `-v + 2^47` wraps negative | `+32768` | **`+127`** |

**The divergent domain is two intervals of width `2^47`, not two points.** The
first correct values on either side are `v = ±9,223,231,299,366,420,479`, which
return `±32767` and clamp to `+127` and `-128` respectively.

So the largest positive input quantizes to the **most negative** int8 and the
most negative input quantizes to the **most positive**. The clamp does not
contain the error, it completes it: it takes the sign-flipped intermediate and
maps it onto the opposite saturation point. Clamping therefore does not
restore the sign that would result from non-wrapping arithmetic.

RTL that computes the rounding in a wider intermediate, or that saturates the
add, produces `+127` for `INT64_MAX` where the oracle produces `-128`. That is
the maximum possible error in the quantized value, and it is silent. As with the
`fp_abs` case above, reachability through the real model is not established, the
natural hardware implementation diverges, and F3 must pin it with directed
vectors rather than rely on random operands. **Vectors at the two extremes alone
are not sufficient**: because the divergent domain is two intervals of width
`2^47` rather than two points, F3 must also pin each interval boundary —
`±(2^63 - 2^47)` inside the divergent region and `±(2^63 - 2^47 - 1)` outside
it — since an implementation can get the extremes right and the threshold wrong.

Ternary weights are exactly -1, 0, or +1, so RTL may implement each product as
subtract, skip, or add. Packing codes and invalid-code behavior belong in the
model-image specification.

## Attention and head evaluation

### Attended key-set membership

The key/value set for token `t` is built from `j0 = max(0, t - M_W + 1)` and
`use_op = (j0 > 0)`:

- the ring slots for tokens `j0..t`, in ascending `j`, addressed `j % M_W`;
- preceded by the pinned OP key/value **only when `use_op` is true**, that is
  only from `t >= M_W` onward.

So `nk = t + 1` for `t` in `0..5` and `nk = M_W + 1 = 7` for every `t >= 6`.

The pinned OP entry is not a second copy of a live slot. While `t <= 5` the OP
token is still inside the window and is already contributed by the ring; the
pinned copy is added exactly at the token where the OP token first falls out.
A controller that unconditionally prepends the pinned OP key attends
`nk = t + 2` at `t = 0..5` instead of `t + 1`, double-counting the OP token,
and diverges from the oracle on the very first decision of every operation. At
`t = 0` that is 2 keys where the oracle attends 1.

The scale, exponential, sum, and probability arithmetic all depend on `nk`, so
this is a numeric divergence, not merely an addressing one.

Key *order* within the set is not load-bearing: scores are computed
independently per key, the softmax maximum is an exact comparison, and the sum
and weighted-value accumulations are exact integer additions in Q16.48 with no
intermediate rounding across terms. Membership and `nk` are load-bearing.
RTL may iterate the set in any order; F5 pins that claim (`F5_TOKEN.md`) with
vectors that cross `t = 5` to `t = 6` and wrap the ring at `t` = 6, 12 and
192, each checked against poisoned ring memory so that only slot `t mod 6`
(and the OP copies at `t = 0`) may change, and `nk` is compared on every one.

Q/K dot products sum individually rounded `fp_mul` results. The attention
scale for head dimension 16 evaluates exactly to `FP_ONE/4 =
70,368,744,177,664`; hardwiring it is allowed only with a regression that pins
that equality.

Softmax must preserve the oracle's operation order: subtract max, safe exp,
sum, compute `fp_div(score,sum)` for each score, multiply that probability by
each value element, and add. A shared approximate reciprocal changes rounding
and is not Q16.48-conforming.

The C forward computes final norm and head logits after every token. In
`run_op`, only logits after each B token are consumed to decide the result
bit. Head evaluation after OP, A, and R tokens has no persistent side effect,
so hardware may skip it, but the choice must be explicit:

- a full-forward parity claim compares the head after every token;
- an optimized inference claim compares all persistent barriers after every
  token and logits at every B-token decision point.

The F5 barrier manifest (`F5_TOKEN.md`) tests the full-forward profile: the
head is compared after every one of its 32 token vectors, and its six
operation vectors carry a checksum folded over all 17 logits of every token.

## Ring-buffer state

The C model does not clear K/V rings between operations. Correctness relies on
each slot in the current visible window being overwritten before it is read.
The always-visible OP K/V is replaced at token zero of each operation, and is
first *read* at token `M_W`; see the key-set membership rule above.

RTL may clear memories for hygiene, but clearing is not a substitute for
correct addressing. Tests must run back-to-back streams, cross ring wrap, and
prove that no stale slot becomes visible.

## Audited `int-llm-verilog` donor differences

The public reference is tag `v0.1.0`, commit
`ceb9ac5c0cdb83f0969fae1be80584ed2df3960d`; the copied donor files are
identical there and at the original working commit
`24a983d8fe3c3e14a053ccc8456616711bc7e44c`, which predates the public export.
At the working commit:

- `rtl/common/fixed_math_engine.sv` exposes reciprocal-of-one and divide-by-32
  operations, not general signed `fp_div(a,b)`;
- `rtl/common/reciprocal_divider.sv` computes an unsigned reciprocal quotient
  and cannot replace general BitGPT division without changing rounding;
- `rtl/training/training_signed_divider.sv` is an Apache-2.0 candidate for
  exact signed division with runtime fractional bits, but it belongs to the
  training path and must pass independent BitGPT vectors before adoption;
- the deployed inference scheduler performs RMSNorm, not BitGPT LayerNorm;
- `framed_uart_transport.sv` provides useful SLIP framing patterns but hardcodes
  the MicroGPT model length and command schema;
- UART 115200-8N1 timing is specific to the 12 MHz iCEBreaker top;
- donor module licenses and copied-file provenance must be recorded even when
  both repositories ultimately choose Apache-2.0.

Copying a donor module is an implementation starting point, never parity
evidence.

## Vector-production requirements

`src/bitgpt_int.c dump` covers only widths 8, 16, and 32 and exposes final
operation results, not the necessary internal barriers. It must not be used as
the sole F3–F6 producer, and was not: F3, F4 and F5 produced their vectors
with `ports/fpga/tools/fpga_vectors.c` against the pinned oracle header, and
F6 added the `f6` subcommand of the same producer for the protocol transcript
(`F6_PROTOCOL.md`).

New producers must call the canonical implementation, state vector counts,
include observed real-model values plus directed boundaries, and make the RTL
testbench fail on any missing, extra, malformed, or blank record.
