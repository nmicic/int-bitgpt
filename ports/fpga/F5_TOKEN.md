# Token and operation conformance (F5)

The sequence suite adds 79 attention, 32 whole-token and nine operation
vectors: 1,894 vectors cumulatively. It checks result feedback, persistent
K/V state and the OP token across local-window wraps. Nine operation
vectors comprise six valid operations and three shape faults.

These are finite oracle-conformance tests, not an exhaustive proof of the RTL.
The tables below preserve component-level reference measurements. In particular,
primitive latencies before the shared lane-request register are not the final
device latencies; use `make f6-numbers` for the cumulative implementation.
Use `make f6-gate` to check the current implementation in a clean checkout.

## The producer: `tools/fpga_vectors.c`

`fpga_vectors f5 <out>` is the F4 producer with three more vector kinds. It is
compiled against the pinned `include/fp_math.h`, `include/model_int.h` and
`include/bitgpt_model.h` (all under `ORACLE.sha256`, all pinned again by the
gate), needs the native 128-bit `fp_math` backend, and never re-implements an
oracle primitive. Its mirror of `forward_token()` — whose logits are compared
with the header's after every token, so the mirror cannot drift — now
snapshots the K/V ring state before each token (the OP copies and up to five
previous slots per iteration), computes attention per head exactly as the
header does, and samples `attn` vectors from that stream (a sampler over the
1,170 calls plus every attention of the first traced operation at `t` = 5 to
12, so the crossing and the first wrap appear with real activations); it emits
a `token` vector for the first fourteen tokens, every `t = 0`, every 37th token
and `t = 192`; and after the lockstep loop it emits the six operations it
traced as `run` vectors with their result, token count and logit checksum.
Every F3 and F4 rule stands: the producer aborts before writing a vector if
anything diverges.

| Kind | Directed | Lockstep | Total | Of which |
| --- | --- | --- | --- | --- |
| `lane` | 340 | 1,040 | 1,380 | unchanged from F3 (4 divide-by-zero) |
| `round` | 36 | 0 | 36 | unchanged from F3 |
| `ln` | 21 | 97 | 118 | unchanged from F3 (4 `LN_DEGENERATE`) |
| `quant` | 25 | 98 | 123 | unchanged from F3 (9 faults) |
| `matvec` | 33 | 84 | 117 | unchanged from F4 (4 invalid-code, 5 shape faults) |
| `attn` | 15 | 64 | 79 | directed `attn/t0`, `t1`, `t4`, `t5`, `t6`, `t7`, `t11`, `t12`, `t192`, `t255` (nk 1, 2, 5, 6, 7, 7, 7, 7, 7, 7), `zeros`, `clamp`, `extreme` (at `t = 6`), `neg` (`t = 3`), `it3_shape` (fault 3); lockstep (`attn/t<trace index>_<it>`) at positions 0–3 and 5–13 in all three iterations, then at 16, 19, 21, 27, 29, 35, 41, 43, 49, 62, 76, 90, 103, 117, 131, 144, 158, 172 and 185 |
| `token` | 3 | 29 | 32 | `token/tok17_shape`, `sig5_shape`, `seg5_shape` (fault 3); lockstep `token/t0` … `t13`, `t25`, `t37`, `t74`, `t111`, `t123`, `t148`, `t172`, `t185`, `t197`, `t222`, `t259`, `t296`, `t333`, `t370`, `t389` (trace indices; positions 0 to 192) |
| `run` | 3 | 6 | 9 | `run/n0_shape`, `n65_shape`, `tok17_shape` (fault 3); `run/op3_n8` (`add` 0xa5 + 0x3c, poison), `op0_n16` (`and`, keep), `op1_n16` (`or`, poison), `op2_n16` (`xor`, keep), `op4_n8` (`sub` 0 − 1, poison), `op3_n64` (`add` 0xffff…ffff + 1, keep) |
| **all** | **476** | **1,418** | **1,894** | 390 lockstep tokens, 25 faults |

The file is text, one vector per line, no blank lines, first line
`F5_VECTORS count=1894 model=int-bitgpt-alu-d32-relu-s1337-v1 attn_scale=0000400000000000 eps=00000000a7c5ac47 tokens=390`;
the five F3/F4 line formats are unchanged and the three new ones are

```text
attn <name> <it> <t> <fault> <nk> q:<32> k:<32> v:<32> kop:<32|-> vop:<32|-> keys:<min(t,5)*32|-> vals:<min(t,5)*32|-> att:<32|->
token <name> <tok> <sig> <seg> <t> <fault> <degenerate> <chk:hex64> logits:<17|-> x:<32|-> k:<96|-> v:<96|-> kop:<96|-> vop:<96|-> keys:<3*min(t,5)*32|-> vals:<3*min(t,5)*32|->
run <name> <op_tok> <a:hex64> <b:hex64> <n> <fault> <r:hex64> <tokens> <chk:hex64> <degenerate> <poison|keep>
```

where every list is of `hex64` words: for `attn`, `q`/`k`/`v` are the
current token's vectors as the testbench writes them into arena A, `kop`/`vop`
the OP copies to preload (required when `t ≥ 6`), `keys`/`vals` the previous
slots to preload in ring order and `att` the 32 words the engine must write;
for `token`, `k`/`v` are the three iterations' ring stores after the token and
the preload lists cover all three iterations; `chk` is the checksum
`chk = rotl(chk, 1) xor logit` over the 17 logits in index order from 0 at
command acceptance, continued over every token of a `run`. Its SHA-256 is
pinned in the gate
(`de00019671bb2534e5fd982d32c9acd6d80638f21144ab14a6b2355445d16a68`); the
file is a deterministic function of the producer and the pinned header.

## The RTL

All new RTL is original to this repository (nothing new is copied or forked
from the donor; `PROVENANCE.md` is unchanged). Every arithmetic step of the
attention unit is a request to the F2 lane — `fp_mul`, `fp_safe_exp`,
`fp_div` are the donor blocks, never re-implemented — and the sequencer issues
only the engine's existing commands, so the F3 and F4 units are used exactly
as their own vectors proved them.

| File | Role |
| --- | --- |
| `rtl/bitgpt_attention_unit.sv` | **new.** Command kind 6: store k and v (arena A 96–159) to ring slot `t mod 6` of iteration `it` (footprint words `3358 + (it·6 + slot)·32 + d` and `3934 + …`) and, when `t = 0`, to the OP copies (`4510 + it·32 + d`, `4606 + …`) — the only footprint writes the engine makes outside the debug port; then, per head of 16, for every visible key (the OP copy when `t ≥ 6`, then slots `j mod 6` for `j = max(0, t − 5) … t`) read the key from the footprint and form the score, keep the signed maximum, exponentiate the differences, sum, divide, and accumulate the weighted values from the footprint, scores and exponentials in arena S 0–6 and probabilities in 8–14, `att` to A 160–191. Faults: 3 when `it > 2` before anything is written, 2 on a zero softmax divisor, 1 on a lane internal error |
| `rtl/bitgpt_embed_unit.sv` | **new.** Command kind 7: `x[d] = tok_emb[tok][d] + sig_emb[sig][d] + seg_emb[seg][d]` in wrapping 64-bit arithmetic from footprint words `1169 + tok·32`, `1713 + sig·32`, `1873 + seg·32` to arena A 0–31; fault 3 for `tok > 16`, `sig > 4` or `seg > 4` before any write |
| `rtl/bitgpt_sequencer.sv` | **new.** Wraps the engine's command port: kinds 1–7 and unknown kinds pass straight through to the core, so every unit vector still drives the same core; kind 8 `TOKEN` and kind 9 `RUN` are microprograms of `EMBED`, `LAYERNORM`, `QUANTIZE`, `MATVEC` and `ATTENTION` in the order `forward_token()` and `run_op()` impose, the tensor betas read from footprint words `3345 + 3·kind + layer` and the head's from 3357, the quantizer's scale handed to the matvec, the logits folded into the checksum; a sub-command fault ends the command with that fault code. The debug port is served only while the sequencer is idle |
| `rtl/bitgpt_engine.sv` | kinds 6 and 7 added (states `E_ATTN_WAIT`, `E_EMBED_WAIT`), the attention unit's arena A, arena S, footprint and lane requests and the embedding unit's footprint and arena A requests merged into the existing port muxes; the four-way lane request mux (LayerNorm, quantizer, attention, direct lane commands) is now registered before `bitgpt_lane_port` (the timing fix below) |
| `rtl/bitgpt_engine_icepi_top.sv` | the fit probe: the sequencer-wrapped engine with `bitgpt_ebr64 #(.WORDS(5120))` behind it, driven by the 64-bit xorshift LFSR that issues commands (kinds 0–9, so `TOKEN`, `RUN` — with `n` bounded to 1–8 so a random run ends within a few million cycles — and the unknown kind 0 all occur, opcodes 0–7) and debug accesses whenever the engine is idle, folding every result word into a 64-bit signature that reaches the LEDs |
| `sim/bitgpt_engine_sim_top.sv`, `sim/engine_tb.cpp` | the sequencer-wrapped engine with the footprint adapter, and the Verilator testbench extended to the three kinds: it now takes the model image as its second argument and loads it into the footprint through the debug port before the first `token` or `run` vector (and again after a vector that overwrote footprint words), poisons the ring area with per-vector canaries, preloads the ring from the vector, issues the command with a per-kind cycle limit, and checks every word named above; a vector file lacking any of the eight kinds is refused |

The commands: kind 6 `ATTENTION` with `arg0[1:0]` = `it`, `[15:8]` = `t`;
`result_lo` = the last `att` word (A 191), `result_hi` = `nk`, `aux` = the
last head's maximum score. Kind 7 `EMBED` with `arg0[4:0]` = `tok`, `[10:8]`
= `sig`, `[18:16]` = `seg`; `result_lo` = `x[31]`, `result_hi` = 32. Kind 8
`TOKEN` with `arg0[4:0]` = `tok`, `[10:8]` = `sig`, `[18:16]` = `seg`,
`[31:24]` = `t`; `result_lo` = `logits[1]`, `result_hi` = `logits[2]`, `aux`
= this token's checksum, `cmd_degenerate` = any LayerNorm of the token
reported degenerate. Kind 9 `RUN` with `arg0` = `a`, `arg1` = `b`,
`arg2[4:0]` = the op token, `arg2[14:8]` = `n` (1–64); `result_lo` = `r`,
`result_hi` = tokens completed (`3n + 1`), `aux` = the checksum over every
token; fault 3 for `n = 0` or `n > 64` before any token. Fault codes are
unchanged (1 lane internal error, 2 divide by zero, 3 shape, 4 invalid ternary
weight code, 5 footprint bounds, 6 unknown command).

## Parity and latency

```text
F5_PARITY=PASS vectors=1894 lane=1380 round=36 ln=118 quant=123 matvec=117 attn=79 token=32 run=9 faults=25 degenerate=4 trace_tokens=390 sim_cycles=605132260 attn_fault=5-5 attn_nk1=28445-28445 attn_nk2=62223-62287 attn_nk3=95249-95657 attn_nk4=128171-128411 attn_nk5=148574-148574 attn_nk6=186077-194871 attn_nk7=176509-228361 lane_fp_div=29-8581 lane_fp_mul=143-143 lane_inv_sqrt=18-3231 lane_op6=12-12 lane_op7=12-12 lane_safe_exp=18-3935 lane_wide_div=29-6565 lane_wide_mul=133-133 ln128=39009-39099 ln32=9015-12123 ln32_affine=13687-16795 matvec128x3=524-524 matvec128x32=5637-5733 matvec128x5=885-900 matvec32x12=893-893 matvec32x128=9477-9477 matvec32x17=1212-1212 matvec32x255=18110-18110 matvec32x32=2373-2469 matvec32x4=289-301 matvec32x6=431-467 matvec32x8=597-597 matvec32x96=7109-7109 matvec_fault=5-316 quant128=34604-35132 quant32=12388-21100 run_fault=1-10 run_n16=67762472-67775010 run_n64=273067590-273067590 run_n8=33553064-33558328 token=827479-1426355 token_fault=9-9
```

The run takes about 80 s in Verilator (605 million cycles, 273 million of
them the 64-bit `add`). The testbench fails on the first disagreement — a
result half, a fault flag or code, `nk`, an `att` word, a ring word that
changed when it should not have or did not change when it should have, a
logit, `x`, a ring store, `r`, a token count, a checksum, the degenerate flag,
plus everything F3 and F4 checked — and on any blank, malformed, missing or
extra line. Before the arm was pinned, six hand-forged files (an `att` word,
`nk`, a logit, a token checksum, `r`, a run checksum) were each refused with
the named field, for example
`F5_PARITY=FAIL vector=attn/t6 att[31] expected=0x00001f23c4cfa7e0 actual=0x00001f23c4cfa7e6`
and `F5_PARITY=FAIL vector=run/op3_n8 chk expected=0xaefe3f273f802d60 actual=0xaefe3f273f802d69`.

The spans are engine-level command latencies (`cmd_cycles`, from acceptance
to `cmd_done`) as in F3 and F4. Every span that passes through the lane moved
by exactly the one cycle the new request register adds per lane operation:
the eight lane spans by one (`fp_mul` 143, `wide_mul` 133, `fp_div` 29–8,581),
the LayerNorms by their lane-operation count (a 32-word LayerNorm 9,015–12,123,
affine 13,687–16,795, a 128-word one 39,009–39,099), the quantizations
likewise (12,388–21,100 and 34,604–35,132); the matvec spans, which use no
lane operation, are unchanged from F4. Attention costs about 30,000–34,000 cycles
per visible key — for each of the two heads a key needs 16 `fp_mul` for the
dot product, the scale `fp_mul`, one `fp_safe_exp` (18–3,935 cycles), one
`fp_div` (29–8,581) and 16 `fp_mul` for its weighted value — so one key is
28,445 cycles and seven keys 176,509–228,361, the spread being the
data-dependent lengths of the early-exiting exponential and of the divider.
A whole token is 827,479–1,426,355 cycles: three seven-key attentions account
for up to about 685,000 of it, the thirteen BitLinears (each a plain
LayerNorm, a quantization and a matvec) and the seven affine LayerNorms for
most of the rest. An 8-bit operation (25 tokens) is 33,553,064–33,558,328
cycles, a 16-bit one (49 tokens) 67,762,472–67,775,010, the 64-bit `add`
(193 tokens) 273,067,590. At the 50 MHz constraint that is 16.5–28.5 ms per
token and 0.67 s, 1.36 s and 5.46 s per operation — arithmetic on gated spans,
not a measured token. F6 measured the same three widths end to end on the
protocol top, from the `RUN` frame to its `RESULT`: 33,553,066, 67,762,474 and
273,067,592 cycles, the sequencer's span plus two (`F6_PROTOCOL.md`); F7 then
measured the same three widths on the loaded part and read back exactly those
three counts (`F7_SILICON.md`). The fault spans are 5 (attention iteration), 9
(token shape) and 1–10 (run shape) cycles.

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
