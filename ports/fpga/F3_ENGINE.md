# Numeric primitive conformance (F3)

The primitive suite covers the fixed-math lane, round/clamp, LayerNorm
and quantizer: 1,657 vectors in its component baseline. The cumulative
engine suite retains these tests. Faults and degenerate outputs are
checked explicitly, not discarded from the parity claim.

These are finite oracle-conformance tests, not an exhaustive proof of the RTL.
The tables below preserve component-level reference measurements. In particular,
primitive latencies before the shared lane-request register are not the final
device latencies; use `make f6-numbers` for the cumulative implementation.
Use `make f6-gate` to check the current implementation in a clean checkout.

## The producer: `tools/fpga_vectors.c`

`fpga_vectors f3 <out>` is compiled against the pinned `include/fp_math.h`,
`include/model_int.h` and `include/bitgpt_model.h` (all under `ORACLE.sha256`,
all pinned again by the gate) and needs the native 128-bit `fp_math` backend.
It never re-implements an oracle primitive. Its "mirror" is `forward_token()`
written out with capture hooks and built only from the header's own
`layernorm()`, `bitlinear()` steps and `fp_*()` calls; it runs in lockstep
with the header's `forward_token()` on the same token stream, compares every
mirror LayerNorm element-wise with `layernorm()`, every mirror BitLinear with
`bitlinear()`, the logits after every token, and the run bits with `run_op()`,
and aborts before writing a vector if anything diverges. The directed vectors
sit at the contract boundaries; a vector whose oracle step would divide by zero
is written with `fault=1` and no scale, which is the required RTL behaviour.

| Kind | Directed | Lockstep | Total | Of which |
| --- | --- | --- | --- | --- |
| `lane` | 340 | 1,040 | 1,380 | 4 divide-by-zero (`fp_div/zero_den*`, `wide_div/zero_den`) |
| `round` | 36 | 0 | 36 | both `round_to_int` wrap intervals, ±2 around each edge |
| `ln` | 21 | 97 | 118 | 4 `LN_DEGENERATE` (`ln/narrowing_wrap`, `ln/narrowing_wrap_neg`, `ln/var_eps_wrap`, `ln/var_eps_wrap_affine`); the 128-bit sum-of-squares wrap in `ln/extremes_alternating` |
| `quant` | 25 | 98 | 123 | 9 faults, one at each `amax` with `s == 0` (`quant/scale_zero0..8`); `127 * 2^33` in `quant/scale_boundary*`; `fp_abs(INT64_MIN)` in `quant/abs_wrap*` |
| **all** | **422** | **1,235** | **1,657** | 390 lockstep tokens |

The file is text, one vector per line, no blank lines, first line
`F3_VECTORS count=1657 model=int-bitgpt-alu-d32-relu-s1337-v1 attn_scale=0000400000000000 eps=00000000a7c5ac47 tokens=390`:

```text
lane  <name> <op> <a:hex128> <b:hex128> <expect:hex128> <check:full|low> <div0> <err>
round <name> <m:hex64> <r:int>
ln    <name> <n> <affine> <degenerate> x:<hex64,...> g:<hex64,...|-> b:<hex64,...|-> out:<hex64,...>
quant <name> <n> <beta:hex64> <fault> xn:<hex64,...> amax:<hex64> s:<hex64> xq:<int,...> scale:<hex64|->
```

Its SHA-256 is pinned in the gate
(`76a8c3c58b3113cf9843c16c2fa638e4f79f9000b2b76414366034ef83fc97a5`): the
file is a deterministic function of the producer and the pinned header, so a
regressed header or an edited expectation moves a pinned digest. The
`PROTOCOL.md` obligations are discharged as follows: the degenerate
`fp_inv_sqrt` rule ("return zero and continue, set `LN_DEGENERATE`") is pinned
by the four degenerate vectors, whose engine answers and `cmd_degenerate` flag
must both match; the three LayerNorm boundaries each have a directed vector
(the `ss` wrap, the `fp_w_to_i64` narrowing wrap, the `var + EPS` wrap); the
nine `s == 0` values are all nine faults. Over the 390-token lockstep stream
neither the degenerate condition nor an `s == 0` occurred — the counts 9 and 4
are exactly the directed vectors — which is an observation about this model on
this stream, not a proof that the model never reaches them.

## The RTL

All new RTL is original to this repository (nothing new is copied or forked
from the donor; `PROVENANCE.md` is unchanged) and uses the lane's asynchronous
active-low reset, so the sim top lints without the `SYNCASYNCNET` waiver and
only the fit top, which instantiates the donor reset synchroniser, carries it.

| File | Role |
| --- | --- |
| `rtl/bitgpt_lane_port.sv` | wraps `bitgpt_fixed_math_lane`: one 128-bit request, limbs collected into a 128-bit `result`, `done` pulse, `busy`, OR'd `divide_by_zero` and `internal_error` |
| `rtl/bitgpt_round_clamp.sv` | `round_to_int` followed by the clamp to [−128, 127] with the oracle's wrapping int64 semantics, as a two-stage pipeline: stage one forms `|v| + 2^47` as one addition (`−v + 2^47 == ~v + 2^47 + 1`), stage two negates the 18-bit quotient and clamps; `out_valid` two cycles after `in_valid` |
| `rtl/bitgpt_layernorm_unit.sv` | the seven steps of the header's `layernorm()` over 32 or 128 words of arena A: 128-bit sum; mean by O2 bias-and-shift (add `n−1` when negative, arithmetic shift); `d = x − mean` wrapping; 128-bit sum of the unshifted squares through the lane's `OP_WIDE_MUL`; `var` as the low 64 bits of `asr48(trunc(ss / n))`, the narrowing that wraps; `arg = var + EPS` wrapping, registered; `inv = fp_inv_sqrt(arg)` through the lane, `degenerate` when `arg <= 0`; per element `fp_mul(d, inv)` and, affine, `fp_mul(v, g) + b` with `g`, `b` read from the footprint. Any `n_log2` other than 5 or 7 is a shape fault |
| `rtl/bitgpt_quantizer_unit.sv` | steps 2–5 of `bitlinear()` over arena N: `amax = max(AMAX_MIN, |xn|)` under a signed compare (so `fp_abs(INT64_MIN)` never wins), `s = fp_div(127·FP_ONE, amax)` through the lane, `xq = clamp(round_to_int(fp_mul(xn, s)))` into arena Q, `scale = fp_div(beta, s)`, a divide-by-zero fault when `s == 0`; `amax`, `s`, `scale` stay readable |
| `rtl/bitgpt_engine.sv` | arenas A (512×64: `x`@0 `h`@32 `qkv`@64 `att`@160 `tmp`@192 `y`@320), N (128×64), Q (128×8), S (64×64); the footprint port to the external 5,120×64 memory; the lane, the two units and the rounder behind one command port; a debug port into every memory, served only while idle; `cmd_cycles` counting from acceptance to `cmd_done` |
| `rtl/bitgpt_f3_icepi_top.sv` (now `rtl/bitgpt_engine_icepi_top.sv`) | the fit probe: the engine with `bitgpt_ebr64 #(.WORDS(5120))` behind it, driven by a 64-bit xorshift LFSR that issues commands (kinds 0–5, opcodes 0–7, so both unknown kinds and both rejected opcodes occur) and debug accesses (all eight space codes, all 16,384 footprint addresses, so the bounds fault occurs) whenever the engine is idle, folding every result word into a 64-bit signature that reaches the LEDs so nothing is optimised away |
| `sim/bitgpt_f3_sim_top.sv` (now `sim/bitgpt_engine_sim_top.sv`), `sim/f3_tb.cpp` (now `sim/engine_tb.cpp`) | the engine with the footprint adapter, and the Verilator testbench that consumes every vector line through the command and debug ports |

The command port: `cmd_kind` 1 `LANE` (`cmd_op` = lane opcode, `arg0/arg1` =
a, `arg2/arg3` = b; result = the 128-bit response), 2 `ROUND` (`arg0` =
value; `result_lo` = sign-extended code), 3 `LAYERNORM` (`arg0[3:0]` n_log2,
`[12:4]` src_base in A, `[13]` dst_is_n, `[22:14]` dst_base, `[23]` affine,
`[37:24]` gain_base and `[51:38]` bias_base as footprint words), 4 `QUANTIZE`
(`arg0[3:0]` n_log2, `arg1` = beta; `result_lo` = s, `result_hi` = scale,
`aux` = amax). Fault codes: 1 lane internal error (the two undefined opcodes),
2 divide by zero, 3 shape, 5 footprint bounds, 6 unknown command. Debug
spaces: 0 footprint, 1 A, 2 N, 3 Q, 4 S. The footprint is addressed by
payload word, `(image offset − 448) / 8`, exactly as `MEMORY.md` lays the
image out; the testbench writes the vectors' gain and bias rows there before
an affine LayerNorm and reads arena N or Q back after each command.

## Parity and latency

```text
F3_PARITY=PASS vectors=1657 lane=1380 round=36 ln=118 quant=123 faults=9 degenerate=4 trace_tokens=390 sim_cycles=8781429 lane_fp_div=28-8580 lane_fp_mul=142-142 lane_inv_sqrt=17-3230 lane_op6=11-11 lane_op7=11-11 lane_safe_exp=17-3934 lane_wide_div=28-6564 lane_wide_mul=132-132 ln128=38752-38842 ln32=8950-12058 ln32_affine=13590-16698 quant128=34474-35002 quant32=12354-21066
```

The testbench fails the run on the first disagreement — a result half, a
fault flag, the degenerate flag, an output word, a quantized code, `amax`, or
a scale present when the oracle faulted — and on any blank, malformed, missing
or extra line. Before the gate was wired, eight hand-forged vector files (a
lane result, a round code, an LN output word, a quantized code, the degenerate
flag, a fault flag, `amax`, and a divide-by-zero flag) were each refused with
the named field.

The spans are **engine-level command latencies**: `cmd_cycles`, counted from
the engine's acceptance of the command to `cmd_done`, including the engine's
own state machine, the lane handshake and, for the units, every arena and
footprint access. They are not the F2 lane-level held-request-to-last-limb
figures and are not compared to them; the minima 28 (a divide by zero) and 17
(inverse square root of a nonpositive argument) are early exits, and 11 is the
rejection of an undefined opcode. `ln32` to `quant128` are the first measured
costs of the two units: a 32-word LayerNorm costs 8,950–12,058 cycles
(13,590–16,698 affine), a 128-word one about 38,800, a 32-word quantization
12,354–21,066 and a 128-word one about 34,700, all dominated by the lane's
serial divisions and inverse square root. F5 measured the per-token totals
(827,479–1,426,355 cycles, `F5_TOKEN.md`) and F6 the complete operations from
the `RUN` frame to its `RESULT` (`F6_PROTOCOL.md`).

## Reproduction and hardware boundary

The current cumulative suite is the `f6` arm. From the repository root:

```sh
make f6-vectors
make f6-engine-lint
make f6-engine-sim
```

For commit-bound build, route and evidence checks on the pinned tools:

```sh
make f6-gate
make f6-tamper
make f6-numbers
```

Requirements: GCC or Clang, Verilator, a C++17 compiler, Yosys,
nextpnr-ecp5, ecppack, Python 3 and Git. See [EVIDENCE.md](EVIDENCE.md).
The suite's sub-unit and token tests are simulation-only. The bounded physical
test of the complete protocol device is in [F7_SILICON.md](F7_SILICON.md).
