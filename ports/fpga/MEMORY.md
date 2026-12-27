# Memory inventory and F2 mapping

Every tensor and buffer the executed oracle touches, with exact sizes,
lifetimes, and the port behavior RTL must provide. Sizes are counted from the
pinned sources, not estimated.

Normative sources: `include/bitgpt_model.h`, `include/fp_math.h`,
`models/alu_d32_relu_s1337.h`. Numeric rules live in `docs/ORACLE_SEMANTICS.md`.

`fixed_t` is 8 bytes. Ternary weights are one `int8_t` per weight in C and two
bits per weight in the packed image.

## Model constants

`M_D=32`, `M_L=3`, `M_LOOP=3`, `M_H=2`, `DH=16`, `M_W=6`, `M_VOCAB=17`,
`M_NSIG=5`, `M_SIG_NONE=4`, `M_SIG_MOD=4`, `M_QMAX=127`, `M_OP_BCAST=0`,
`M_ACT_RELU=1`.

`M_LOOP=3` and `M_L=3` are equal here, so `l = it % M_L` is the identity and
each layer is visited exactly once. RTL must still compute the modulo rather
than hardwire `l = it`, or it silently forbids every future looped variant.

## Non-ternary tensors

| Tensor | Shape | Values | Bytes |
| --- | --- | --- | --- |
| `tok_emb` | 17 x 32 | 544 | 4,352 |
| `sig_emb` | 5 x 32 | 160 | 1,280 |
| `seg_emb` | 5 x 32 | 160 | 1,280 |
| `ln1_w{0,1,2}` | 3 x 32 | 96 | 768 |
| `ln1_b{0,1,2}` | 3 x 32 | 96 | 768 |
| `ln2_w{0,1,2}` | 3 x 32 | 96 | 768 |
| `ln2_b{0,1,2}` | 3 x 32 | 96 | 768 |
| `qkv_b{0,1,2}` | 3 x 96 | 288 | 2,304 |
| `proj_b{0,1,2}` | 3 x 32 | 96 | 768 |
| `fc1_b{0,1,2}` | 3 x 128 | 384 | 3,072 |
| `fc2_b{0,1,2}` | 3 x 32 | 96 | 768 |
| `lnf_w` | 32 | 32 | 256 |
| `lnf_b` | 32 | 32 | 256 |
| **subtotal** | | **2,176** | **17,408** |
| `{qkv,proj,fc1,fc2}_w{0,1,2}_beta` | 12 scalars | 12 | 96 |
| `head_w_beta` | 1 scalar | 1 | 8 |
| **total** | | **2,189** | **17,512** |

`models/manifest.json` reports 39,584 parameters. That count is
`2,176 + 37,408` and excludes the 13 beta scales, which are derived
quantization constants rather than trained parameters. The image must still
carry all 2,189 values.

### Embedding rows the stream never addresses

Two regions of the embedding tables are dead on the executed path. Both are
carried anyway so the image reproduces the canonical tensor bytes and
fingerprint. **Do not compact either out.**

| Region | Bytes | Why it is never read |
| --- | --- | --- |
| `seg_emb` row 3 | 256 | `SEG_R = 4` leaves index 3 unused |
| 10 of the 17 `tok_emb` rows | 2,560 | only 7 token IDs are ever presented |
| **total** | **2,816** | |

`run_op` (`bitgpt_model.h:129-141`) presents exactly two kinds of token to
`forward_token`: `op_tok`, which the protocol restricts to
`M_OP_IDS = {4, 5, 6, 10, 11}`, and `BIT0 + bit`, which is 1 or 2 because
`BIT0 = 1` and `BIT1 = 2` (`:11-12`). The addressed set is therefore
`{1, 2, 4, 5, 6, 10, 11}` — 7 rows of 17, so 10 rows of 32 `fixed_t` are never
fetched.

This is 2,816 bytes, 10.5% of the model image, and it is worth stating precisely
because it is the one obvious size reduction available. It is not free: dropping
the rows changes the packed image, hence its SHA-256, hence the device-pinned
identity constant, and the head still writes all 17 logits. F1 answered the
question: the canonical image keeps all 17 rows (`IMAGE.md`), because the
round-trip gate reconstructs the fingerprint's byte domain and `tok_emb`'s
full 544 values are in it. F2 reserves the full canonical resident model; a
future loader could store less only as an explicit residency optimization
after verifying the complete image, never as an image-format change. F6 built
the loader and took no such optimization: `rtl/bitgpt_model_loader.sv` stores
the full canonical image, and in fact stores 448 bytes *more* than the
residency table charges, because the header must be readable back for a
repeated `MODEL_CHUNK` (below).

## Ternary tensors

| Tensor | Shape (out x in) | Weights | Packed bytes |
| --- | --- | --- | --- |
| `qkv_w{0,1,2}` | 3 x (96 x 32) | 9,216 | 2,304 |
| `proj_w{0,1,2}` | 3 x (32 x 32) | 3,072 | 768 |
| `fc1_w{0,1,2}` | 3 x (128 x 32) | 12,288 | 3,072 |
| `fc2_w{0,1,2}` | 3 x (32 x 128) | 12,288 | 3,072 |
| `head_w` | 17 x 32 | 544 | 136 |
| **total** | | **37,408** | **9,352** |

37,408 weights at two bits is 74,816 bits, which is 9,352 bytes, 4,676 16-bit
words, or 1,169 64-bit words with no padding. Every tensor's weight count is a
multiple of 32, so each tensor also starts on a 64-bit boundary without
padding. F1 fixed the codes (`IMAGE.md`): two-bit pairs packed LSB-first,
`00` = 0, `01` = +1, `10` = −1, and `11` invalid — a loader rejects it rather
than mapping it to a value.

Weights are stored row-major, `wt + o * in + i`, and consumed in that order by
the accumulator loop. The packer must preserve this order; the F1 round trip
proves it by reconstructing the canonical `int8_t` bytes.

## Model image total

17,512 non-ternary + 9,352 ternary = **26,864 bytes** of tensor payload; the
F1 image header adds 448 bytes on the wire, for a 27,312-byte image
(`IMAGE.md`). The resident 26,864 is 20.5% of the four SPRAMs.

## Persistent runtime state

Lives across tokens. Survives from one operation into the next in C.

| Buffer | Shape | Values | Bytes | Written | Read |
| --- | --- | --- | --- | --- | --- |
| `kring` | 3 x 6 x 32 | 576 | 4,608 | every token, slot `t % 6` | attention, keys `j0..t` |
| `vring` | 3 x 6 x 32 | 576 | 4,608 | every token, slot `t % 6` | attention, keys `j0..t` |
| `kop` | 3 x 32 | 96 | 768 | token 0 only | attention, `t >= 6` only |
| `vop` | 3 x 32 | 96 | 768 | token 0 only | attention, `t >= 6` only |
| `op_tok` | scalar | 1 | 1 | token 0 only | only if `M_OP_BCAST` |
| **total** | | **1,345** | **10,753** | | |

`op_tok` is captured at token zero but `M_OP_BCAST=0` makes it dead on the
executed path. Keep the capture, and keep it out of the arithmetic, so a
future `M_OP_BCAST=1` model needs no state change.

**Sizing rule for this document.** Every byte count here is the width the
hardware needs, not the width the C declaration happens to occupy. The two
coincide for `fixed_t`, which is 64 bits in C because the arithmetic is 64-bit.
They do not coincide for `op_tok`, declared `static int` at
`bitgpt_model.h:77` but holding a token ID below `M_VOCAB = 17`, so it is
charged 1 byte and not 4. The same rule governs the counters in the transport
table.

The rings are never cleared between operations. Correctness depends on every
slot in the visible window having been overwritten before it is read, and on
the OP key/value being read only from `t >= 6`. See the key-set membership
rule in `docs/ORACLE_SEMANTICS.md`.

## Per-token scratch

Dead at the end of `forward_token`.

| Buffer | Values | Bytes | Lifetime |
| --- | --- | --- | --- |
| `x` | 32 | 256 | whole token; mutated by both residual adds |
| `h` | 32 | 256 | LN1/LN2/LNF output into BitLinear |
| `qkv` | 96 | 768 | q, k, v as three 32-value slices |
| `att` | 32 | 256 | attention output into PROJ |
| `tmp` | 128 | 1,024 | FC1 output, ReLU in place, FC2 input |
| `y` | 32 | 256 | PROJ and FC2 output before residual |
| **subtotal** | **352** | **2,816** | |

`qkv` is declared `3 * M_D` and `tmp` is declared `4 * M_D`. Both are used at
full declared width. `x` and `tmp` are the buffers read and written in the same
iteration by different stages — `x` by both residual adds, `tmp` by the in-place
ReLU between FC1 and FC2 (`bitgpt_model.h:113-119`).

## BitLinear-internal scratch

Reused by all 13 BitLinear calls; sized for the largest, `in = 128`.

| Buffer | Values | Bytes | Notes |
| --- | --- | --- | --- |
| `xn` | 128 | 1,024 | declared `4 * M_D` fixed_t |
| `xq` | 128 | 128 | declared `4 * M_D` int8_t |

Only `in` entries are live per call: 32 for every call except the three FC2
calls, which use 128.

## Attention-internal scratch

| Buffer | Values | Bytes | Notes |
| --- | --- | --- | --- |
| `sc` | 7 | 56 | scores, then exponentials; `M_W + 1` |
| `kk`, `vv` | 7 + 7 | 0 | C pointers; addresses in RTL, not storage |

`nk` never exceeds 7 and is 7 for every `t >= 6`.

## Decision state

| Buffer | Values | Bytes | Notes |
| --- | --- | --- | --- |
| `logits` | 17 | 136 | written every token; read only after B tokens |
| result `r` | 1 | 8 | accumulates one bit per B token |

## Immutable constants

Read-only after initialization, so they are ROM rather than state. They are
excluded from the runtime and transport totals below, which count mutable state.

**Scope of this section, stated narrowly on purpose.** It inventories the
**numeric constants of the arithmetic path** and the **device identity values
the protocol transmits**. It is *not* a complete list of every immutable number
in a conforming device, and an earlier version claimed to "cover everything the
executed oracle and its transport touch", which is a claim it does not meet: the
structural and encoding constants are absent — the Q16.48 field widths (48
fractional bits, 16 integer), the `fp_exp_dyadic` iteration count of 14, the
byte and word widths of every field, the SLIP framing octets, the CRC
polynomial and its initial value, and the UART divisor derived from clock and
baud. Those belong to the framing and datapath sections that define them, and
duplicating them here would create a second place to get them wrong. The narrow
claim is the one this section keeps.

### From the pinned oracle

| Constant | Bytes | Live on the ReLU profile |
| --- | --- | --- |
| `ATTN_SCALE` | 8 | yes, exactly `2^46` |
| `EPS` | 8 | yes, LayerNorm |
| `AMAX_MIN` | 8 | yes, BitLinear amax floor |
| `GELU_C1`, `GELU_C2` | 16 | no; `M_ACT_RELU = 1` |
| **subtotal** | **40** | 24 live |

Declared together at `bitgpt_model.h:21`. An implementation may fold the three
live values into constants in logic rather than storing them.

### From the pinned fixed-point library

The four constants above are the ones the model file names. They are not the
only immutable values the executed path depends on: `fp_math.h` and the
quantizer carry several more as literals rather than as named globals, and each
one is a number the RTL has to reproduce exactly or diverge. Listing only the
named globals would leave this section's completeness claim false.

| Constant | Value | Bytes | Defined | Read on the executed path |
| --- | --- | --- | --- | --- |
| `FP_HALF` | `2^47` | 8 | `fp_math.h:189` | `round_to_int`, `bitgpt_model.h:39` — every quantizer rounding |
| `FP_ONE` | `2^48` | 8 | `fp_math.h:188` | `fp_div(FP_ONE, ...)` in the `fp_exp` negative branch, `fp_math.h:730`; also builds `EPS` at `bitgpt_model.h:158` |
| `fp_from_int(10)`, negated | `±10 * 2^48` | 16 | `fp_math.h:740-742` | the `fp_safe_exp` clamp |
| `fp_from_int(3)` | `3 * 2^48` | 8 | `fp_math.h:685` | Newton constant in `fp_inv_sqrt`, which runs in every LayerNorm (`bitgpt_model.h:31`) |
| `fp_from_int(M_QMAX)` | `127 * 2^48` | 8 | `bitgpt_model.h:49` | the BitLinear scale numerator |
| `M_QMAX`, `-M_QMAX - 1` | `127`, `-128` | 8 | `bitgpt_model.h:52-53` | the int8 clamp, compared at `int` width |
| `INT64_MAX` | `2^63 - 1` | 8 | `fp_math.h:704` | `fp_inv_sqrt` saturation |
| `INT64_MIN` | `-2^63` | 8 | `bitgpt_model.h:92` | softmax `mx` initializer |
| **subtotal** | | **72** | | all eight rows live |

Every row here is live on the ReLU profile, unlike the oracle table above where
`GELU_C1` and `GELU_C2` are not. Most of these are single-bit values or small
integers, so an implementation will express them as wiring rather than store
them; the byte column is what holding them at declared width would cost, not a
claim that a port must spend it. The clamp bounds are the exception worth care:
the C code compares an `int`, not an `int8_t`, so a port that narrows the
comparison to eight bits changes the result whenever `round_to_int` returns
something outside `[-128, 127]` — which is exactly the case the clamp exists to
catch.

### From the build and the protocol

An earlier version of this section stopped at the four oracle constants, which
left the device's own immutable identity uninventoried even though `PROTOCOL.md`
requires the device to transmit most of it in `HELLO_ACK` and to compare against
the rest at `MODEL_BEGIN` and `MODEL_END`. A device that cannot hold these
cannot implement the protocol.

| Constant | Bytes | Where it is used |
| --- | --- | --- |
| SHA-256 initial hash `H0..H7` | 32 | reset value of the chaining state at each `MODEL_BEGIN` |
| SHA-256 round constants `K[64]` | 256 | one per round; see the transport section's note |
| Device-pinned image length | 4 | `MODEL_BEGIN` validation, `MODEL_CHUNK` bounds, `HELLO_ACK` |
| Device-pinned image SHA-256 | 32 | `MODEL_END` comparison, `HELLO_ACK` |
| Expected model fingerprint | 8 | `HELLO_ACK`; `85a1925897161e9b` for this model |
| `build_id` | 8 | `HELLO_ACK`; defined below |
| Protocol major and minor | 2 | `HELLO` comparison, `HELLO_ACK` |
| Maximum chunk data, 246 | 2 | `HELLO_ACK`; the `LEN` cap of 250 less the 4-byte offset |
| Clock Hz and baud | 8 | `HELLO_ACK` |
| Region base addresses, six regions at 14 bits | 12 | SPRAM address generation |
| **subtotal** | **364** | |

The six region bases are the non-ternary tensor block, the packed ternary block,
`kring`, `vring`, `kop`, and `vop`, each an address into the ganged
16,384 × 64 SPRAM. Per-tensor offsets *within* the non-ternary block are not
listed: they follow from the image layout, and an implementation may compute
them from a base and a stride rather than storing a table. F1 has now said
which is possible (`IMAGE.md`): the image itself carries a 19-entry section
table, and the layout is also fully derived in the spec, so every offset is a
constant of the pinned image — an implementation may read the table or
hardwire the derived bases, and `MODEL_END` check 5 pins the whole image,
table included, so the two cannot disagree on a verified load. F2 generates the
identity header but neither loads the image nor consumes the header. F6 chose
**hardwired derived bases** and does not read the section table at all:
`rtl/bitgpt_model_loader.sv:15-19` maps image byte `448 + 8w + i` to bits
`[8i+7:8i]` of footprint word `w` by arithmetic, and the only header field any
logic consumes is the fingerprint, lifted in flight by the `MODEL_END` path.
The table is stored with the rest of the header and read only if a
retransmission asks for those bytes back, so table reads cost nothing on the
load path (`F6_PROTOCOL.md`).

**`build_id` needs a deterministic definition, and this is it.** This
manifest-based build ID is not implemented in this release; `F6_PROTOCOL.md`
gives the build id the device reports. The definition is the first 8 bytes of
the SHA-256 over a **canonical manifest**, hashed before synthesis and baked in
as a parameter. This avoids the self-reference a bitstream hash would create — a
bitstream cannot contain its own digest. The manifest lists, in a fixed order:

| Group | Contents |
| --- | --- |
| Sources | path and SHA-256 of every RTL source file in the build |
| Generated inputs | path and SHA-256 of every generated source, memory-init, or packed-image file the build consumes, including the F1 packed model image |
| Constraints | the `.pcf` pin constraints and any timing constraints, by content digest |
| Target | top module name, part, package, and speed grade |
| Tools | resolved **executable SHA-256** of `yosys`, `nextpnr-ice40`, and `icepack` |
| Invocation | the full option set and preprocessor defines for each tool, and the place-and-route seed |
| Oracle | the `ORACLE.sha256` digest of the pinned model image |

**Two builds reporting the same `build_id` are not thereby byte-identical, and
an earlier version of this section claimed they were.** Eight bytes is a 64-bit
truncation of a 256-bit digest; it cannot prove byte-identity of anything, and
treating it as proof would let a collision or a manifest gap pass as a match.
The corrected division of labour:

- **`build_id` is a diagnostic lookup tag.** It fits the 8 bytes `HELLO_ACK` has
  for it, it is what an operator quotes when reporting a device's behavior, and
  it is strong enough to distinguish builds in practice. It is not evidence.
- **The full 32-byte canonical-manifest digest and the 32-byte SHA-256 of the
  packed bitstream are the evidence**, retained in the release record rather
  than transmitted. F2 compares those, not `build_id`, when it verifies
  reproducibility.

An earlier version also listed "the exact version strings of `yosys` and
`nextpnr-ice40`" in the manifest and then, two sentences later, required
executable digests instead — both readings stood in the same paragraph. The
executable digest is the correct one: two machines can report identical version
strings while their tool binaries differ. The donor demonstrates *same-machine*
determinism for this flow — two complete synth, place-and-route and pack runs
producing byte-identical bitstreams — but explicitly disclaims cross-machine
reproducibility without a checksum-pinned tool bundle, and records executable
SHA-256 digests for exactly that reason. F2 records those executable digests,
requires two independent same-seed builds to produce one byte-identical
bitstream, and separately routes a second seed without expecting its bytes to
match.
A `build_id` that is a hand-incremented version number is nonconforming, because
the host uses it to decide whether an observed divergence is a known build.

## Oracle inference runtime total

Everything above is state the forward pass itself needs. The next section
inventories the transport and control state — and, held with it for residency
accounting, the forward pass's own datapath and sequencer registers.

10,753 persistent + 2,816 token scratch + 1,152 BitLinear + 56 attention +
144 decision = **14,921 bytes of oracle inference runtime**.

## Transport and control state

Resident on the same part, so it belongs in the same budget. One row is not
transport at all: the 306-byte datapath and sequencer row below is the forward
pass's own register file, inventoried here because it is register-resident. Sizes follow from `PROTOCOL.md`: `LEN` is capped at 250, so a
whole unescaped frame is at most 256 bytes, and the largest device-to-host
frame is `HELLO_ACK` at 64 payload plus 6 header and CRC.

SLIP escaping happens on the fly at the byte level, so neither staging buffer
holds an escaped frame and neither needs the doubled worst case.

This table was an F0 estimate and is now re-costed against what F6 actually
built (`F6_PROTOCOL.md`). Four things moved. The SHA-256 chaining state, the
round working variables and the host-declared digest all live in the digest
core's own block memory rather than in registers, because
`rtl/bitgpt_sha256_serial.sv` puts `K`, the initial vector, `H`, `a`..`h`, two
16-word message buffers and the declaration in one 256x16 RAM. The loader
gained a word-assembly pair the estimate did not have: the 8-byte footprint
word being written and the 8-byte image word read back when a chunk repeats
(`rtl/bitgpt_model_loader.sv:94-97`). And the UART FIFOs were not built at all
— the frame layer back-pressures the receiver and the transmitter directly, so
neither the 128 FIFO bytes nor their 4 pointer bytes exist. Rows the estimate
got right are unchanged.

| Buffer | Bytes | Lifetime | Resides in |
| --- | --- | --- | --- |
| RX frame staging | 256 | one inbound frame | EBR |
| TX frame staging | 128 | one outbound frame | EBR |
| UART line state: RX two-flop synchronizer, RX and TX baud counters, RX and TX shift registers, RX and TX bit counters | 6 | streaming | registers |
| SHA-256 message block and rolling schedule (two 16-word buffers) | 128 | `LOADING` only | EBR |
| SHA-256 chaining state `H` | 32 | `LOADING` only | EBR |
| SHA-256 round working variables `a`..`h` | 32 | one block | EBR |
| SHA-256 message bit length | 8 | `LOADING` only | registers |
| SHA-256 control: round counter, block byte index, schedule index, busy and valid flags | 4 | `LOADING` only | registers |
| CRC-16 register | 2 | one frame | registers |
| Host-declared digest, written through the digest core's byte port | 32 | `MODEL_BEGIN` to `MODEL_END` | EBR |
| Load state: declared length, bytes received, write offset | 12 | `LOADING` to `MODEL_END` | registers |
| Loader word assembly: the footprint word being written, the image word read back for a repeat | 16 | one chunk | registers |
| Frame parser: SLIP escape state, RX and TX byte indices, frame length, parser state | 7 | one frame | registers |
| Frame replay state: last `SEQ`, `TYPE`, chunk offset, ack flags | 8 | one frame to the next | registers |
| Datapath and sequencer registers, itemized below | 306 | whole session | registers |
| `RUN` transaction key: `run_id` 4, `op` 1, `width` 1, `a` 8, `b` 8 | 22 | until the next accepted `RUN` | registers |
| `RUN` originating sequence byte `run_seq` | 1 | until the next accepted `RUN` | registers |
| `RUN` replay outcome: outcome tag 1, stored terminal payload 27 | 28 | until the next accepted `RUN` | registers |
| Protocol negotiation latch | 1 | until `RESET` or a mismatched `HELLO` | registers |
| **total** | **1,029** | | 608 EBR, 421 registers |

The estimate's total was 1,145 (640 EBR, 505 registers); the re-cost is 116
bytes lower, and 96 bytes of register state became EBR state. Bytes are not
the unit the part charges in, though. The three block memories above are one
`DP16KD` each — 256x8 for the RX staging, 128x8 for the TX staging, 256x16 for
the digest core — so the transport costs **3 DP16KD**, and the board top's
gated total is **35 of 56**, the F5 engine's 32 plus these three
(`F6_PROTOCOL.md`). The digest core's RAM is 512 bytes, of which 288 are the
compile-time `K` and initial vector inventoried in the immutable-constants
section above and 224 are the state charged here.

The SHA-256 round constant table `K[64]` is a further 256 bytes, and the
chaining state's initial values `H0..H7` a further 32. Neither is in this table
because neither is state: both are compile-time constants that synthesize to ROM
or distributed LUT. They are inventoried in the immutable-constants section
above. The F2 probe instantiates the four protocol byte memories but not the
SHA/protocol logic; the gate's MODEL_END arm (`F2_FIT.md`) measures that logic
as a second probe. In a one-round-per-cycle core the round-constant table is
272 of 2,110 LC (unenforced measurement), while the serialized core in
`rtl/bitgpt_sha256_serial.sv` keeps K, the initial values, the chaining state,
the working variables, both message buffers and the 32-byte host-declared
digest in one EBR (all 256 of its 16-bit entries: the host digest occupies
240–255, written through the core's host byte port), so there the constants
are part of a one-EBR charge, not a LUT charge, and the whole probe around
that EBR is the pinned 1,748 LC.

### Datapath and sequencer registers

The row above used to read "Scheduler: token index, cycle counter, loop
counters, device state, fault subcode — 104 bytes". That was a placeholder
wearing the shape of a measurement. It named five fields that come to about
twenty bytes, arrived at 104 by no stated route, and silently omitted every
arithmetic register in the design — the 128-bit LayerNorm accumulator, the
divider's remainder and quotient, the multiplier's product, the quantizer's
scale chain. A document whose purpose is to say what is resident cannot leave
out the widest registers in it.

Itemized, by block. Widths follow the pinned source: `fp_math.h:508-524` for the
divider's 112-bit numerator in a 128-bit register, `fp_math.h:658-707` for the
inverse-square-root sequencer, and `bitgpt_model.h:24-36` for the LayerNorm
accumulator.

| Block | Registers | Bytes |
| --- | --- | --- |
| LayerNorm | 128-bit accumulator 16, `mean` 8, `var` 8, `inv` 8, element index and length 2 | 42 |
| Multiply lane | operands 8 + 8, 128-bit product accumulator 16, limb counter 1, sign 1 | 34 |
| Divider, shared by `fp_div` and `fp_w_divs` | 128-bit remainder 16, divisor 16, quotient 16, bit counter 1, sign and flags 1 | 50 |
| Inverse square root | `xn` 8, `y` 8, `y2` 8, `k`/`msb`/`msb_n`/iteration 4 | 28 |
| Safe exponential | argument 8, accumulator 8, squaring temporary 8, term counter 1 | 25 |
| Quantizer | `amax` 8, `s` 8, `scale` 8, rounding temporary 8, element index 1 | 33 |
| Ternary accumulator | `int32` accumulator 4, input index 1, output index 2, row base address 4 | 11 |
| Attention | `dot` 8, `mx` 8, `sum` 8, key index 1, head index 1, `nk` 1, `j0` 1, ring slot 1 | 29 |
| Address and pipeline | three memory address registers 12, read-data pipeline 16 | 28 |
| Sequencer | device state 1, token index 4, position `t` 4, `it` 1, `l` 1, element index 1, cycle counter 8, fault subcode 2 | 22 |
| Microsequencer | micro-PC 2, stage and phase 1, return/nest state 1 | 4 |
| **total** | | **306** |

Two aliases are taken and stated rather than assumed. LayerNorm's `sum` and `ss`
are one 128-bit register, because `sum` is fully consumed into `mean` before
`ss` begins accumulating at `bitgpt_model.h:27-29`. `fp_div` and `fp_w_divs`
share one divider, since `fp_div`'s 112-bit numerator fits the 128-bit datapath
the wide division already needs and the two are never in flight together.

Two overlaps are deliberately **not** taken. The multiply lane is charged once;
F2 selected and routed that single-lane profile, while the earlier four-wide
possibility is outside the accepted profile. The `fp_safe_exp` and
`fp_inv_sqrt` sequencers are charged
separately even though both iterate over the multiply lane — Newton for the
inverse square root, repeated squaring for the exponential — because merging
them is a scheduling decision no one has made yet.

This table was the **F0 specification of what F2 had to account for, not a
flop prediction.** F2 synthesis reports 612 FF for the memory/arithmetic
probe, including its synthetic exerciser but excluding the scheduler and
protocol controller, which F6 later built on the ECP5 (`F6_PROTOCOL.md`). That
real count does not replace the 421-byte checklist for those blocks and must
not be compared to it as if both had the same unit or scope.

Two properties of the table follow from how it was built and should be kept in
view whenever it is quoted. It is **unshared**: apart from the two aliases named
above, every block is charged its own registers, including blocks whose
lifetimes the transport table marks as disjoint. And it is **byte-rounded**,
because this is a memory document and bytes are its unit; a field of three flags
and a field of sixty-four bits both round up to whole bytes, which is harmless
for a memory total and misleading for a flop count. The physical-mapping section
below states what those two properties do to any attempt to turn 421 bytes into
a number of flip-flops.

### Aliasing, stated explicitly

Two rows above would otherwise be miscounted, so the aliases are enumerated
rather than assumed. An earlier draft of this table charged 13 bytes for the
`RUN` parameters and result, which is below even the fully aliased figure.

- **`RUN` transaction key, 22 bytes, no alias available for the operands.** The
  protocol fields are `run_id` 4, `op` 1, `width` 1, `a` 8, `b` 8, and
  `result` 8, or 30 bytes named. `result` is the one true alias: it is the same
  value as the inference `r` already charged 8 bytes in the decision-state
  table, so it is not charged twice. That leaves **22**.
- **The operands cannot alias RX staging.** `a` and `b` are read once per
  result bit for the whole operation, which runs for seconds, while RX staging
  must stay free to receive `STATUS`, `ABORT`, `RESET`, and `HELLO` during
  `RUNNING`. They must be copied out of staging into dedicated registers at
  `RUN` acceptance.
- **`op` does not usefully alias `op_tok`.** The persistent `op_tok` byte holds
  the token ID from `M_OP_IDS`; `RESULT` must echo the protocol code `0x20` to
  `0x24`. The reverse map over five entries is cheap, but the byte is charged
  here rather than claiming a saving worth 1 byte.
- **The key and the live operation parameters are one copy, not two.** This is
  the one deliberate sharing in the table, and it is what makes `PROTOCOL.md`'s
  replay rule implementable. The fields the device compares are the same
  registers the operation itself reads; the only change is that they are
  **retained after the operation ends** rather than released. Hence the lifetime
  "until the next accepted `RUN`" and not "one operation". An implementation that
  freed them at completion could not perform the consistency check that turns a
  reused `run_id` into `ERR_RUN_ID_REUSE` rather than a wrong replay.
- **The replay outcome claims no alias.** Its 27-byte stored payload duplicates
  `run_id`, `op`, `width`, and `result` on purpose: it must survive unchanged
  after the operation ends, so it cannot share storage with live state. Sized for
  the larger of the two terminal responses, `RESULT` at 27 bytes rather than
  `ERR` at 7. It is charged in full.

Three lifetime facts keep this bounded:

- the SHA-256 state exists only in `LOADING` and is dead in `READY` and
  `RUNNING`, so it never overlaps the forward pass in time;
- `MODEL_CHUNK` adds an SPRAM **write** stream into the image region, which the
  access streams below do not include, but `LOADING` and `RUNNING` are mutually
  exclusive states, so it never contends with them;
- the RX and TX staging buffers **are** live during `RUNNING`, because
  `HELLO`, `STATUS`, `RESET`, and `ABORT` are answered while an operation
  runs. They therefore need EBR that the inference scratch does not share, or
  a port of their own. This is the one transport region the scheduler cannot
  ignore.

## Combined total

| Region | Bytes |
| --- | --- |
| Model image | 26,864 |
| Oracle inference runtime | 14,921 |
| Transport and control | 1,029 |
| **total** | **42,814** |

Model image plus oracle runtime is 41,785 bytes; adding transport gives
**42,814 bytes**. Two different percentages can be taken from that, and an
earlier version of this paragraph ran them together:

- as a **capacity hypothetical** — if every byte were placed in SPRAM — 42,814
  is 32.7% of the 131,072-byte SPRAM, against 31.9% without transport. This is
  a statement about headroom, not about this design;
- as **mapped payload**, under the physical assignment given later in this
  document, only 37,616 bytes are SPRAM-resident: **28.7% of SPRAM address
  space**. The other 5,198 bytes are 4,776 in EBR (31.1% of the 15,360-byte EBR
  capacity) and 422 in register-resident state.

**Neither percentage is an occupancy figure, and both understate consumption.**
They divide payload bytes by capacity bytes, which is the reasoning the mapping
section below contradicts on both resources: the SPRAM assignment gangs **4 of
4** primitives to obtain a 64-bit port, and the F2 arena mapping uses **21 of
30** blocks, because a 64-bit port costs four ganged `SB_RAM40_4K` however
little of each is used. Quote the primitive counts, not the byte percentages,
whenever the question is whether the part has room. The 422 bytes are likewise
**bytes of register-assigned state, not a flip-flop count** — see the ledger's
own warning below. F2 reports 612 FF for its memory/arithmetic probe; the
complete protocol device was built only on the ECP5, where it routes 6,343 FFs
(`F6_PROTOCOL.md`).

Transport contributes **zero bytes to SPRAM**, so the 0.8-point difference in the
first bullet is an artifact of the hypothetical and must not be read as
transport's cost. Transport's real footprint is 608 bytes of EBR — 12.7% of this
design's 4,776-byte EBR payload, but only 3.96% of the device's 15,360-byte EBR
capacity — and 115 of the 421 ledger bytes of registers; the other 306 are the
oracle datapath's own, tabulated in this section for residency, not because they
are transport. The whole transport-and-control section, datapath row included,
is 2.4% of the undifferentiated byte total and a much larger share of both
scarce resources. Capacity is not the constraint on this part; ports and cycles
are.

The F1 packed image carries a header, and F1 has now defined it (`IMAGE.md`):
**448 bytes** — magic, version, sizes, model id, geometry, the artifact and
payload digests, the fingerprint field `MODEL_END` check 3 reads at bytes
[96, 104), and a 19-entry section table. The image on the wire is therefore
27,312 bytes, and the wire-side total is 42,814 + 448 = **43,262 bytes**
(33.0% of SPRAM under the same capacity hypothetical, against 32.7% without
the header). The residency table above still says 26,864 deliberately. F2
reserves payload residency but has no loader. F6's loader decides it: **all
448 header bytes survive**, stored at footprint words 4702..4757, because
`PROTOCOL.md`'s repeated-`MODEL_CHUNK` rule requires reading back the bytes
resident at any offset and a retransmission may land in the header
(`rtl/bitgpt_model_loader.sv:21-30`). It costs no new memory: the engine's
geography ends at word 4702 and `bitgpt_ebr64` is already instantiated at
5,120 words, so the header lands in block RAM the device had already spent.
Check 3's fingerprint field is still consumed while it streams past, so the
header changes no capacity conclusion here.

## Port requirements

Three access streams must be independently addressable in the same cycle.

1. **Ternary weight read.** The accumulator loop reads one 2-bit code per
   cycle to sustain one MAC per cycle.
2. **Quantized activation read.** The same loop reads `xq[i]` in the same
   cycle. `xq` is read `in * outn` times per BitLinear, up to 4,096 times for
   FC1 and FC2, so it must not share a port with the weights.
3. **Non-ternary operand read.** Gains, biases, embeddings, and K/V. These are
   phase-separated from the MAC loop and may share one port among themselves.

Attention has the same shape: `fp_mul(q[...], kk[n][...])` reads `qkv` scratch
and K/V state in one cycle, so those two must also be in different memories.

Single-port memories suffice everywhere else. Every read-after-write in the
oracle is either separated by a full loop pass or is an in-place element update
whose read and write the sequencer must keep apart — the softmax
`sc[n] = fp_safe_exp(sc[n] - mx)` at `bitgpt_model.h:103`, and ReLU's rewrite of
`tmp` below:

- the ring slot for token `t` is written before the attention loop reads it;
- `xn` is fully written by LayerNorm before the amax scan reads it;
- `xq` is fully written before the accumulator loop reads it;
- `tmp` is written by FC1, rewritten in place by ReLU, then read by FC2;
- `x` is read three times per LayerNorm and written once per residual.

**The softmax case must not be justified by primitive latency, and an earlier
version of this section did exactly that** — it claimed "at least fourteen
`fp_mul` latencies stand between the read and the write", which would make the
separation automatic. It is not. `fp_safe_exp` at `fp_math.h:742` returns zero
directly for any argument below `-10`, performing **no multiplies at all**, and
that path is taken by exactly the elements a softmax makes small. The
minimum-latency case is therefore a single compare and a store, not fourteen
multiplies. The read-write separation on `sc` is an obligation the
scheduler owes, not a property the arithmetic or F2's synthetic exerciser
supplies. F5's attention unit (`F5_TOKEN.md`) holds it by construction rather
than by latency: it reads `sc[n]` from arena S into a register, issues the
`fp_safe_exp` request to the lane, and writes the exponential back only when
the lane responds, so the read and the write of one word are never in the same
cycle on any path, the early-exit one included. F6's protocol top keeps that
property rather than re-opening it: the loader reaches the footprint through
the sequencer's existing debug port, one word at a time under a ready/valid
handshake and only while the device is `LOADING`, so it adds no new arena
access path. The evidence is that the 1,894-vector parity line is byte-identical
at F6 to F5's, spans included (`F6_PROTOCOL.md`).

There is no same-cycle read-during-write of one address anywhere on the
executed path, so no memory needs write-forwarding.

## F2 physical mapping

F2 confirms the primitive organization below with real synthesis and three
strict place-and-route runs: two deterministic seed-1 builds and one seed-2
build (`make f2-gate`). `F2_FIT.md` lists the reference routes.

**SPRAM, four `SB_SPRAM256KA` ganged as 16,384 x 64.** One 64-bit `fixed_t`
per cycle, one shared address port.

| Region | 64-bit words | Bytes |
| --- | --- | --- |
| Non-ternary tensors | 2,189 | 17,512 |
| Packed ternary weights | 1,169 | 9,352 |
| K/V rings and OP K/V | 1,344 | 10,752 |
| **used** | **4,702** | **37,616** |
| **free** | 11,682 | 93,456 |

On the ECP5 retarget (`F2_FIT.md`) this gang does not exist:
`bitgpt_ebr64` backs 5,120 x 64 words of `DP16KD` behind the same contract,
enough for the 4,702 used words with 418 spare, and every address from 5,120
up is a bounds fault by contract. The 11,682 free words above are an iCE40
fact only.

F3 instantiates this map in RTL (`rtl/bitgpt_engine.sv`, `F3_ENGINE.md`) and
F4's matvec unit reads the packed weight rows and the bias words from it by
payload word (`rtl/bitgpt_matvec_unit.sv`, `F4_MATVEC.md`); `pack-check`
proves the 1,169 ternary words equal the header's tensors. F5's attention unit
writes the K/V rings and OP copies (words 3358–4701) and reads them back, the
embedding unit reads the three embedding tables and the sequencer the beta
words 3345–3357, all by payload word (`F5_TOKEN.md`); the ring stores are the
engine's only footprint writes outside the debug port.
The engine addresses the footprint by payload word, `(image offset − 448) / 8`,
little-endian, so the image of `IMAGE.md` is the memory content verbatim:
`QKV_W` at word 0 (288 words), `PROJ_W` 288 (96), `FC1_W` 384 (384), `FC2_W`
768 (384), `HEAD_W` 1,152 (17), `TOK_EMB` 1,169 (544), `SIG_EMB` 1,713 (160),
`SEG_EMB` 1,873 (160), `LNF_W` 2,033, `LNF_B` 2,065, `LN1_W` 2,097 (96),
`LN1_B` 2,193, `LN2_W` 2,289, `LN2_B` 2,385, `QKV_B` 2,481 (288), `PROJ_B`
2,769 (96), `FC1_B` 2,865 (384), `FC2_B` 3,249 (96), `BETAS` 3,345 (13),
tensors end at 3,358; then the K ring 3,358 (576), the V ring 3,934 (576),
the OP K 4,510 (96) and OP V 4,606 (96), end 4,702. The arenas are built as
reckoned below: A 512 x 64 (`x` at 0, `h` 32, `qkv` 64, `att` 160, `tmp`
192, `y` 320), N 128 x 64 (`xn`), Q 128 x 8 (`xq`) and S 64 x 64 (scores
0–7, probabilities 8–15, logits 16–32). On the ECP5 the engine probe infers
32 `DP16KD`: 20 in the footprint adapter and 12 across the four arenas and
the lane's three arithmetic memories. The iCE40 EBR reckoning below is not
re-measured for the engine and no UP5K figure for it exists.

**`op_tok` is the one byte of persistent runtime state that appears in neither
map, and that is deliberate rather than an omission.** The persistent-runtime
table totals 10,753 bytes; the SPRAM row above is 10,752, because `op_tok` is a
1-byte scalar written once per operation and read never on this profile
(`M_OP_BCAST = 0`). Putting a scalar in a 64-bit-wide ganged SPRAM would spend a
whole word and an address-port cycle on it, and putting it in EBR would spend a
block. It is a register, held by the sequencer alongside the token index — and
it stays counted where it already is, in the persistent-runtime table, not added
a second time to the register ledger below. An earlier version of this section
left the byte unassigned, so the two tables disagreed by one with no stated
reason. Should a future model set
`M_OP_BCAST = 1`, `op_tok` becomes a live input to every token's embedding sum
and its placement is still correct: a register is exactly what a value read on
every token wants to be.

**EBR, `SB_RAM40_4K`.** The 21 arena blocks below never contend with SPRAM;
the arithmetic lane uses seven additional EBRs for operands, division, and
nonlinear work state.

| Region | Bytes |
| --- | --- |
| `x`, `h`, `qkv`, `att`, `tmp`, `y` | 2,816 |
| `xn`, `xq` | 1,152 |
| `sc`, `logits`, result | 200 |
| inference subtotal | 4,168 |
| transport EBR share, from the table above | 608 |
| **subtotal** | **4,776** |

4,776 bytes is 38,208 bits, which is **10 of the 30 EBRs by capacity alone**.
That figure is a floor, not a count, and quoting it as a count would repeat
exactly the payload-divided-by-capacity reasoning rejected above for SPRAM.

`SB_RAM40_4K` is 4,096 bits at a maximum width of ×16, so **a 64-bit port costs
four ganged EBRs**, and depth rounds up to 256 words per slice. The port
requirements above then forbid the cheapest sharing, since `xq` and the
activation scratch must stay independently addressable. The F0 reckoning under
those rules, instantiated unchanged by F2, is:

| Memory | Organization | EBRs |
| --- | --- | --- |
| `x`, `h`, `qkv`, `att`, `tmp`, `y` | 352 words rounded to 512 x 64 | 8 |
| `xn` | 128 words rounded to 256 x 64 | 4 |
| `xq` | 128 x 8 | 1 |
| `sc`, `logits`, result | 25 words rounded to 256 x 64 | 4 |
| RX and TX staging, FIFOs, SHA block | four byte-wide memories | 4 |
| **reckoned** | | **21** |

F2 infers exactly **21 arena EBRs** plus **seven arithmetic EBRs**, or 28/30 in
the routed probe. The seven are one multiplier operand RAM, one general signed
divider RAM, four slices of the nonlinear work file, and one donor reciprocal
RAM. All four SPRAMs, all 28 EBRs, and the sole DSP survive all three routes; the
synthesized JSON contains no unmapped memory and no `$mem*` or distributed-RAM
cell. The two remaining EBRs are the hard memory margin for later phases as
built. F5 needed no barrier buffer
or spill: attention's scores and probabilities live in arena S and the rings in
the footprint (`F5_TOKEN.md`), so the block RAM count did not move (32 `DP16KD`
on the ECP5). F6 needed no new arena buffer either: its three new block
memories — RX staging, TX staging and the digest core's RAM — are separate
`DP16KD` instances, so the count moved 32 to 35 by addition rather than by
re-sharing an arena (`F6_PROTOCOL.md`). Any later buffer that needs more must
still change the documented sharing plan explicitly rather than treating byte
capacity as permission.

For calibration, the donor's comparable Q16.48 design on this family reports
**20 EBR for its full board top**, 12 for its core-only baseline, and 14 for its
pre-transport fit probe. An earlier version of this paragraph attributed the
core-only 12 to the full board, which understated the donor's block-RAM usage by
eight. Those are its numbers for its architecture, not a prediction for this one.

The 422 bytes of register-resident state — the 421-byte ledger plus `op_tok` —
are held in flip-flops rather than block RAM, so they are not counted in either
table above. **They are 422 bytes, not 422 flip-flops**, and no flop count
follows from them: the ledger rounds sub-byte fields up to whole bytes, and
synthesis will merge, retime, and add flops this ledger cannot see. Any
restatement of this figure elsewhere must keep the unit.

**That figure is a provisional implementation allocation. It is not a bound in
either direction, and it must not be quoted as one.** Earlier versions of this
document called it a floor and converted it to "about 4,040 flip-flops" as a
minimum. Both claims are withdrawn. The conversion was arithmetic — 505 × 8 on
the estimate's ledger — but the premise it rests on is that every byte in the
table is a byte the hardware must hold, and that premise does not survive
inspection of the table itself:

- **Sub-byte fields are charged a whole byte and then multiplied by eight.**
  The multiply lane's `sign 1`, the divider's `sign and flags 1`, the SHA
  control block's `busy and valid flags 1`: each is a handful of flops charged
  as eight. Byte granularity is the right unit for a memory ledger and the
  wrong one for a flop count, and the ×8 conversion turns every such row into a
  systematic overstatement.
- **Two rows charge 32 bits for values that cannot reach 32 bits.** The
  Sequencer row charges `token index 4` and `position t 4`, but a stream is
  `1 + 3n` tokens, so even at `n = 64` the index stays under 193 and one byte
  holds it. The Address and pipeline row charges `three memory address
  registers 12`, but the SPRAM map above is 16,384 × 64, which is 14 address
  bits. Those two rows alone are overcharged by about twelve bytes before the
  ×8 is applied.
- **Mutually exclusive state is summed.** The lifetimes column already says so:
  the SHA-256 chaining state, working variables, and control indices — 76 bytes
  together — are marked `LOADING` only, while the datapath rows are live only
  during `RUNNING`. A design that time-shares them would pay once, not twice.
  Whether one should is a scheduling decision, but the sum assumes the answer.
- **The replay row restates the key row.** `RUN` transaction key is 22 bytes and
  `RUN` replay outcome adds a 28-byte stored terminal payload, most of whose
  fields are the `run_id` and result the two adjacent rows already retain.

The ledger is an implementation checklist, not a one-sided estimate.
Omitted state can increase an allocation, while narrower fields, lifetime
overlays and memory placement can decrease it. Neither direction is guaranteed.
Keep the 306-byte datapath/sequencer row separate from the 421-byte register
total, and both separate from a measured flip-flop count.

So the direction remains unknown for the **complete** implementation, and no
honest percentage of the part's 5,280 flops can be computed from this byte
ledger. F2's real probe result is 612 synthesized FF and 2,816 packed LCs. The
table's continuing role is to name what the scheduler/protocol must account
for, not to predict how much of the residual fabric it consumes; F6 built those
blocks only on the ECP5 (`F6_PROTOCOL.md`).

Ganging the SPRAMs gives one 64-bit access per cycle system-wide. That is
sufficient only because activations live in EBR. The concurrent pairs above
are always one SPRAM access and one EBR access, never two SPRAM accesses.

Open decisions this mapping does not close:

- `SB_SPRAM256KA` read data is registered, one cycle late, and its
  read-during-write behavior on a single address is not relied on here. The F2
  adapter implements that registered response; the scheduler must absorb it
  without introducing a same-address read/write dependency.
- The alternative is four independently addressed 16-bit banks, which costs
  four cycles per `fixed_t` fetch but allows four concurrent streams. Adopt it
  only if measurement shows the accepted ganged arrangement starves the
  scheduler. F6's measurement does not: every latency span in the gated parity
  line is unchanged from F5, and the protocol layer adds exactly two cycles to a
  complete operation (`F6_PROTOCOL.md`), so the four-bank alternative stays
  unadopted. F2 establishes fit, not scheduler contention.
- Whether `logits` belongs in EBR or registers depends on whether the optimized
  inference profile in `docs/ORACLE_SEMANTICS.md` is chosen, since that profile
  evaluates the head only after B tokens.

F2 reports 28 EBR, four SPRAM, one DSP, and no distributed or unmapped memory.
`F2_FIT.md` records the commands, the reference routes, and the later-phase
boundary.
