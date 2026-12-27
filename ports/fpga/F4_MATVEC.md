# BitLinear conformance (F4)

The BitLinear suite adds 117 matrix vectors, including 84 checks on the
model's real tensors, for a component-baseline total of 1,774 vectors.
The cumulative engine suite retains them and checks the packed model
against the same canonical tensor bytes.

These are finite oracle-conformance tests, not an exhaustive proof of the RTL.
The tables below preserve component-level reference measurements. In particular,
primitive latencies before the shared lane-request register are not the final
device latencies; use `make f6-numbers` for the cumulative implementation.
Use `make f6-gate` to check the current implementation in a clean checkout.

## The producer: `tools/fpga_vectors.c`

`fpga_vectors f4 <out>` is the F3 producer with a fifth vector kind. It is
compiled against the pinned `include/fp_math.h`, `include/model_int.h` and
`include/bitgpt_model.h` (all under `ORACLE.sha256`, all pinned again by the
gate), needs the native 128-bit `fp_math` backend, and never re-implements an
oracle primitive. Its mirror of `forward_token()` now compares every mirror
BitLinear output with the header's `bitlinear()` byte for byte before
applying the caller's ReLU or residual add, and samples matvec vectors from
that stream with the activations the quantizer produced, the packed weight
words and biases as the image holds them, and the destination the sequencer
will use. The directed vectors are hand-written rows at the contract
boundaries or, for the five real shapes, the image's own tensors; wherever a
real tensor is involved the expectation comes from `bitlinear()` itself.
Every F3 rule stands: the producer aborts before writing a vector if anything
diverges.

| Kind | Directed | Lockstep | Total | Of which |
| --- | --- | --- | --- | --- |
| `lane` | 340 | 1,040 | 1,380 | unchanged from F3 (4 divide-by-zero) |
| `round` | 36 | 0 | 36 | unchanged from F3 |
| `ln` | 21 | 97 | 118 | unchanged from F3 (4 `LN_DEGENERATE`) |
| `quant` | 25 | 98 | 123 | unchanged from F3 (9 faults) |
| `matvec` | 33 | 84 | 117 | 4 invalid-code faults (`matvec/invalid_row0`, `invalid_row2_last`, `invalid128_word3`, `invalid_all_row1`), 5 shape faults (`matvec/shape_in64`, `shape_outn0`, `shape_a_overflow`, `shape_s_overflow`, `shape_residual_s`); lockstep 22 QKV (32→96, bias, into A 64), 17 PROJ (32→32, bias and residual into A 0), 17 FC1 (32→128, bias and ReLU into A 192), 16 FC2 (128→32, bias and residual into A 0), 12 HEAD (32→17, no bias, into S 16) |
| **all** | **455** | **1,319** | **1,774** | 390 lockstep tokens, 18 faults |

The file is text, one vector per line, no blank lines, first line
`F4_VECTORS count=1774 model=int-bitgpt-alu-d32-relu-s1337-v1 attn_scale=0000400000000000 eps=00000000a7c5ac47 tokens=390`;
the four F3 line formats are unchanged and the fifth is

```text
matvec <name> <in> <outn> <bias_en> <relu> <residual> <dst_is_s> <dst_base> <scale:hex64> <fault> <rows_ok> w:<hex64,...|-> xq:<int,...> bias:<hex64,...|-> x:<hex64,...|-> acc:<int|-> y:<hex64,...|->
```

where `w` holds the `outn · in / 32` packed weight words in image order, `xq`
the `in` activations the testbench writes into arena Q, `bias` the `outn`
biases (or `-`), `x` the residual operands preloaded into the destination (or
`-`), `rows_ok` the rows the engine must write (`outn`; the faulting row's
index for fault 4; 0 for fault 3), `acc` the last processed row's int32
accumulator and `y` the `rows_ok` results.

Its SHA-256 is pinned in the gate
(`c1d091cca52d8110b634c517bbf754bda67bc98bf77a77e287c85495ca157028`); the
file is a deterministic function of the producer and the pinned header, so a
regressed header or an edited expectation moves a pinned digest. The directed
matvec vectors: `zeros32` (every row is its bias), `acc_max32` and
`acc_min128` (all-ones rows against ±127 and −128, the accumulator extremes
for each width), `scale_int64_min`, `scale_minus1`, `scale_int64_max`,
`scale_dense` and `scale_dense_negative` (accumulators 1, −1, 3 and 2 against
each scale, so the low-64 truncation of accumulator × scale is exercised in
both signs), `scale_zero_bias`, `bias_wrap` (1 × `INT64_MAX` plus
`INT64_MAX`, wrapping), `relu`, `relu_bias`, `residual_wrap` (`INT64_MIN` and
`INT64_MAX` residual rows), `relu_then_residual` (the order the header's
callers impose), `dense_a_top` (12 rows ending at word 511 of A) and
`dense_s_top` (4 rows ending at word 63 of S), `dense128_relu` and
`dense128_residual` (the FC2 width), `outn255` (the largest `outn`, 255 rows
from A 1), `qkv_l0`, `proj_l1`, `fc1_l2`, `head` and `fc2_l0` (real tensors
of the image at the shapes and destinations the model uses), the four
invalid-code cases (the code in row 0; in the last row of four; in the fourth
word of a 128-wide row; a row of nothing but `11` after a valid row with a
residual) and the five shape cases.

`fpga_vectors pack-check <model_image.bin>` is the same binary's second
command: it repacks `QKV_W`, `PROJ_W`, `FC1_W`, `FC2_W` and `HEAD_W` from the
header under `IMAGE.md`'s assignment (value `i` at bits `2·(i mod 32)+1 :
2·(i mod 32)` of little-endian word `i / 32`; `00` = 0, `01` = +1, `10` = −1)
and compares them word for word with the packed image at the section offsets
`IMAGE.md` publishes, printing `PACK_CHECK=PASS words=1169 image_bytes=27312
path=...`. The gate runs it against the image its own `pack-model` step just
produced and pins the word count; the lockstep vectors then carry those same
words into the engine, so the weights the matvec parity is proven on are the
weights the image holds.

## The RTL

All new RTL is original to this repository (nothing new is copied or forked
from the donor; `PROVENANCE.md` is unchanged). `rtl/bitgpt_ternary_accumulator.sv`
— the F2 pinned donor fork, the tamper harness's regression target — is
instantiated unchanged inside the matvec unit as instance `ternary`.

| File | Role |
| --- | --- |
| `rtl/bitgpt_matvec_unit.sv` | **new.** For each of `outn` rows: fetch the row's one (32 inputs) or four (128 inputs) packed words from the footprint into a register, stream the codes two bits per cycle through the ternary accumulator in lockstep with the arena Q read of the same index, fault 4 on a `11` code, then 32 serial shift-and-add steps forming the low 64 bits of accumulator × scale, the bias word from the footprint (when enabled), ReLU (when enabled), the residual read-modify-write of the destination word (when enabled), the write to A or S, next row. Shape faults (`in_log2` not 5 or 7, `outn == 0`, `dst_base + outn` past 512 in A or 64 in S, residual with `dst_is_s`) are raised in `S_CHECK` before any memory is touched. Every memory word is captured in a register before use and each cycle performs one 64-bit operation, the F3 timing lesson applied at design time; no timing fix was needed |
| `rtl/bitgpt_engine.sv` | command kind 5 `MATVEC` added (below), fault code 4, state `E_MATVEC_WAIT`; the unit shares the footprint port and the arena Q read port with the F3 units through the engine's existing muxes |
| `rtl/bitgpt_engine_icepi_top.sv` | the fit probe, renamed from `bitgpt_f3_icepi_top.sv`: the engine with `bitgpt_ebr64 #(.WORDS(5120))` behind it, driven by a 64-bit xorshift LFSR that issues commands (kinds 0–5, so kind 5 and the unknown kind 0 both occur, opcodes 0–7) and debug accesses (all eight space codes, all 16,384 footprint addresses) whenever the engine is idle, folding every result word into a 64-bit signature that reaches the LEDs |
| `sim/bitgpt_engine_sim_top.sv`, `sim/engine_tb.cpp` | renamed from `bitgpt_f3_sim_top.sv` and `f3_tb.cpp`: the engine with the footprint adapter, and the Verilator testbench that consumes every vector line through the command and debug ports; for a matvec it writes the weight words at footprint word 0 and the biases at word 2,048, the activations into Q and the residual operands into the destination, issues kind 5, then reads back every row it must find written and every row it must find unchanged |

The command: `cmd_kind` 5 `MATVEC` with `arg0[3:0]` in_log2 (5 or 7),
`[11:4]` outn, `[12]` bias_en, `[13]` relu, `[14]` residual, `[15]` dst_is_s,
`[24:16]` dst_base, `[38:25]` w_base and `[52:39]` bias_base as footprint
words, `arg1` = scale, activations from arena Q; `result_lo` = the last row's
`y`, `result_hi` = rows written, `aux` = the last row's int32 accumulator
sign-extended. Fault codes are now 1 lane internal error, 2 divide by zero, 3
shape, 4 invalid ternary weight code, 5 footprint bounds, 6 unknown command;
the F3 kinds 1–4 and the debug port are unchanged. The footprint is addressed
by payload word, `(image offset − 448) / 8`, so the sequencer will pass the
`MEMORY.md` word offsets of `QKV_W` (0), `PROJ_W` (288), `FC1_W` (384),
`FC2_W` (768) and `HEAD_W` (1,152) plus the per-layer row offsets as
`w_base`, and the bias sections likewise.

## Parity and latency

```text
F4_PARITY=PASS vectors=1774 lane=1380 round=36 ln=118 quant=123 matvec=117 faults=18 degenerate=4 trace_tokens=390 sim_cycles=9395975 lane_fp_div=28-8580 lane_fp_mul=142-142 lane_inv_sqrt=17-3230 lane_op6=11-11 lane_op7=11-11 lane_safe_exp=17-3934 lane_wide_div=28-6564 lane_wide_mul=132-132 ln128=38752-38842 ln32=8950-12058 ln32_affine=13590-16698 matvec128x3=524-524 matvec128x32=5637-5733 matvec128x5=885-900 matvec32x12=893-893 matvec32x128=9477-9477 matvec32x17=1212-1212 matvec32x255=18110-18110 matvec32x32=2373-2469 matvec32x4=289-301 matvec32x6=431-467 matvec32x8=597-597 matvec32x96=7109-7109 matvec_fault=5-316 quant128=34474-35002 quant32=12354-21066
```

The testbench fails the run on the first disagreement — a result half, a
fault flag or code, the rows-written count, the last accumulator, an output
row, a row that should not have been written, plus everything F3 checked —
and on any blank, malformed, missing or extra line, including a `y` list
whose length disagrees with `rows_ok`. Before the arm was pinned, five
hand-forged matvec vector files (a `y` word, the accumulator, `rows_ok`, the
fault flag, a weight word) were each refused with the named field, for
example `F4_PARITY=FAIL vector=matvec/zeros32 last y expected=0xfff0e00000000001
actual=0xfff0e00000000007`; the eight F3 forgeries are those `F3_ENGINE.md`
records.

The spans are engine-level command latencies (`cmd_cycles`, from acceptance
to `cmd_done`), as in F3, and the F3 spans are unchanged. The matvec costs
about 74 cycles per 32-input row and about 176 per 128-input row, of which 32
are the serial scale multiply and 32 or 128 the code stream: QKV (32→96)
7,109, PROJ (32→32) 2,373–2,469, FC1 (32→128) 9,477, FC2 (128→32)
5,637–5,733, HEAD (32→17) 1,212, the largest directed shape (32→255) 18,110;
the residual and bias variants differ by the extra footprint and arena reads.
Summed over one token (three layers of QKV, PROJ, FC1 and FC2, then the head)
the matvecs come to about 75,000 cycles, 1.5 ms at 50 MHz, before the
LayerNorms, quantizations and attention — arithmetic on gated spans, not a
measured token; F5 measured the per-token totals (`F5_TOKEN.md`) and F6 the
complete operations behind the protocol (`F6_PROTOCOL.md`). `matvec_fault` runs from 5
cycles (a shape fault refused in `S_CHECK`) to 316 (an invalid code reached
only after a valid row).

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
