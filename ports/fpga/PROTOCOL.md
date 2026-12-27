# Int-BitGPT host protocol, version 1.0

The wire contract between a host and an Int-BitGPT accelerator. The
complete device RTL implements this contract; its finite simulation tests are
in `F6_PROTOCOL.md`, with reference silicon tests in `F7_SILICON.md`.

Physical parameters and application framing are separate concerns throughout.
Changing the baud rate must not change one byte of any frame, any hash, or any
message length.

The donor's `framed_uart_transport.sv` hardcodes MicroGPT's model length and
command schema. Its SLIP mechanics may be reused; its schema may not. Record
provenance for anything copied.

## 1. Physical layer

| Parameter | Value |
| --- | --- |
| Encoding | UART 8N1: one start bit, eight data bits, no parity, one stop bit |
| Flow control | none |
| Bit order on the wire | LSB first, as UART defines |
| Default baud | 115200, mandatory |
| Optional baud | 1000000 |

At a 12 MHz system clock, 115200 needs a divisor of 104 for an actual
115,384.6 baud, a 0.16% error, and 1000000 needs a divisor of 12 with no
error. 3 Mbaud is **not** offered: four clocks per bit leaves no receive
oversampling margin at 12 MHz. At the 50 MHz clock of the ECP5 board in
`BOARD.md` the divisors are 434 (115,207.4 baud, a 0.006% error) and 50
(exact); the Icepi Zero designs use 434, the F6 protocol top included, and
the gate pins that divisor in the transcript it replays (`F6_PROTOCOL.md`).

The optional 1 Mbaud rate is a **compile-time build profile, not a negotiated
capability**. There is no in-band rate switch, and there must not be one: the
host would have to change its own rate at a point in the byte stream that it
cannot observe the device reaching, and a lost or corrupted switch command would
leave the two ends at different rates with no shared rate on which to recover.

A device therefore runs at exactly one rate, fixed when its bitstream was built,
and reports it in `HELLO_ACK`. That report is what makes the profile checkable:
a host that opened the port at the wrong rate sees framing errors rather than a
`HELLO_ACK`, retries at the other rate, and then confirms the reported value
matches the rate it is using. `MEMORY.md` charges no state for this, because
there is none — the divisor is a constant in the build.

A full model image is 27,312 bytes — F1's packed image, `IMAGE.md`. At 246
data bytes per `MODEL_CHUNK` that is 112 chunks, 111 full and one 6-byte tail,
and at the 256-byte unescaped frame ceiling the bytes alone cost 2.48 s at
115200 and 0.29 s at 1 Mbaud.

**Those two figures are the wire time, not the load time.** Section 8 makes the
load stop-and-wait, so each of the 112 chunks also pays an `ACK` round trip, and
section 12 assumes that the FT231X holds a short inbound reply for its
16 ms default latency timer. That is 16.5 ms per chunk at 115200 and 16.1 ms at
1 Mbaud — in both cases the assumed timer, not the baud rate:

| Rate | Latency timer | Chunk bytes | ACK waits | Load |
| --- | --- | --- | --- | --- |
| 115200 | 16 ms default | 2.48 s | 1.85 s | **4.33 s** |
| 1 Mbaud | 16 ms default | 0.29 s | 1.80 s | **2.09 s** |
| 115200 | 1 ms minimum | 2.48 s | 0.17 s | **2.65 s** |
| 1 Mbaud | 1 ms minimum | 0.29 s | 0.12 s | **0.41 s** |

So the 1 Mbaud profile is worth 8.6x on the bytes and 2.1x on the load, and only
recovers the rest if the host also lowers the latency timer. A host that wants a
fast load should do both; a host that does neither is waiting on a USB timer
rather than on this device. As in section 12, the protocol must not *require*
the host to change that setting.

**These are unescaped-frame estimates under the 16 ms assumption.** Two
things are excluded:

- SLIP expansion. 256 bytes is the *unescaped* frame ceiling. Escaping doubles
  every `0xC0` and `0xDB` byte; before F1 that made real wire bytes anywhere
  between 1x and 2x, but the canonical image is now a fixed byte string and
  its escape count is measurable: 207 of its 27,312 bytes (0.76%) are `0xC0`
  or `0xDB`, so payload escaping adds about 1% — frame header and CRC bytes
  escape too, but the days of a 2x ceiling are over;
- device processing per chunk, which is small but was understated here by
  about a factor of forty. A SHA-256 update over 246 bytes spans at most four
  blocks, and the serial compressor is a fixed 2,425 cycles per block
  (`rtl/bitgpt_sha256_serial.sv:21-22`), so the digest bound is at most 9,700
  cycles, **194 µs** at the device's 50 MHz — not the "20 µs at 12 MHz" this
  bullet used to claim. F6 measured the whole wait rather than the digest
  alone: `chunk_ack_latency`, the span from the start of the stop bit of a
  `MODEL_CHUNK`'s last wire byte to the start bit of its `ACK`'s first wire
  byte, is **295–7,731 cycles, 5.9–154.6 µs** over the gated transcript's
  chunk ACKs at divisor 434 (`F6_PROTOCOL.md`). The range is wide because the
  transcript contains both chunks that are absorbed and byte-identical
  repeats, which are read back and compared rather than absorbed
  (`rtl/bitgpt_model_loader.sv:317`). The ACK does follow the absorb: every
  payload byte is offered to the digest path under a ready/valid handshake,
  and "a chunk's ACK is withheld until the last word it completed has been
  acknowledged" (`rtl/bitgpt_model_loader.sv:35-37`), so this is device time
  the host really waits through. It remains under 1% of the 16 ms
  latency-timer wait below and under 0.1% of section 12's 250 ms transport
  timeout.

So the table is an estimate under that latency-timer assumption, not a floor
or a prediction. It was recomputed when F1 fixed the image format at a
448-byte header and 27,312 bytes total. The measured loads did not incur the
16 ms wait: 27,312 bytes in 2.757 s on 7 Sep 2026 and 2.893 s on 22 Dec 2026
(`F7_SILICON.md`), each `ACK` arriving about 1 ms after the wire time of its
chunk and itself (median round trip 23.99 ms, `evidence/f7-20261222/`).

The timeouts in section 12 are derived at the mandatory 115200 and are therefore
valid at either rate.

Nothing above this line appears in any hash.

## 2. Framing

SLIP, RFC 1055, over the raw byte stream.

| Symbol | Byte |
| --- | --- |
| `END` | `0xC0` |
| `ESC` | `0xDB` |
| `ESC_END` | `0xDC` |
| `ESC_ESC` | `0xDD` |

A frame is the unescaped byte sequence below, SLIP-escaped, then delimited by
a trailing `END`. A leading `END` is permitted and lets a host flush the line.
An empty frame, two consecutive `END` bytes, is ignored and produces no reply.

Unescaped frame layout:

```text
TYPE(1) | SEQ(1) | LEN(2, big-endian) | PAYLOAD(LEN) | CRC16(2, big-endian)
```

- `LEN` is the payload length only, at most 250, so an unescaped frame is at
  most 256 bytes.
- `CRC16` is CRC-16/CCITT-FALSE, polynomial `0x1021`, initial value `0xFFFF`,
  no input or output reflection, no final XOR, computed over
  `TYPE | SEQ | LEN | PAYLOAD` before escaping.
- `SEQ` is an 8-bit counter chosen by the host. Every device reply echoes the
  `SEQ` of the command it answers. The device never originates a `SEQ`.

The device never originates a frame. Every device frame answers a host
command, and `RUN` is the only command that can produce two: an immediate `ACK`
confirming acceptance, then — **if the operation is not abandoned by an accepted
`ABORT` or `RESET`** — exactly one terminal response, `RESULT` or
`ERR_INTERNAL`, when it ends. An abandoned operation produces the `ACK` and
nothing further. Silence is therefore always a timeout, an abandonment the host
itself requested, or a rejected `RUN` that never became a transaction — never a
desynchronization.

## 3. Byte and bit order

Two orders are involved and they are not the same. Confusing them is the most
likely way to get a port that passes framing tests and produces wrong results.

- **Protocol scalars are big-endian.** `LEN`, `CRC16`, offsets, lengths,
  operands, results, counters. Most significant byte first.
- **Stream bit order is least-significant-first.** `run_op` consumes bit `i`
  of an operand as `(a >> i) & 1`, for `i` ascending from 0. The A token for
  bit `i` is at stream position `1 + 3i`, the B token at `2 + 3i`, and the fed
  back R token at `3 + 3i`.

So an operand travels as eight big-endian bytes and is consumed
least-significant-bit first. Both statements are true simultaneously.

The model image is an opaque byte sequence at this layer. Its internal layout
belongs to F1, which must specify it explicitly rather than serializing host
memory, so the packer is endian-independent.

## 4. Hash domains

Three separate domains. None substitutes for another, and only one of them
binds the hardware to the certified model.

| Domain | Covers | Algorithm | Authority |
| --- | --- | --- | --- |
| Transport integrity | one frame | CRC-16/CCITT-FALSE | per-frame only |
| Transfer integrity | the image the host meant to send | SHA-256 declared in `MODEL_BEGIN` | the host |
| Image identity | the canonical packed image | SHA-256 pinned in the device build | the device |

A CRC pass means one frame arrived intact.

A match against the host-declared SHA-256 means the bytes the host intended
arrived in the right order, independent of chunk sizes, baud, framing, or
escaping. It says nothing about whether the host intended the right bytes. It
is kept because it fails fast and localizes a bad transfer.

**Only the device-pinned digest binds the hardware to the certificate.** The
device build compiles the canonical packed image's length and SHA-256 as
constants, computes the digest of what it received, and compares against its
own constant. No host can influence that comparison. The F2 gate generates
and hash-pins that header, and its MODEL_END arm synthesizes, routes and
simulates the comparator that consumes it, `rtl/bitgpt_model_end_check.sv`,
with the pinned image passing and each of the five checks failing under an
injected fault (`F2_FIT.md`); wiring that comparator to the frame layer and
the loader was owed at F6 and is done. `rtl/bitgpt_model_loader.sv` drives
`rtl/bitgpt_model_end_path.sv` byte by byte from the validated frame payload
and refuses `MODEL_END` on a digest, length or fingerprint mismatch; the F6
transcript exercises the refusal as well as the acceptance
(`F6_PROTOCOL.md`).

### Why the fingerprint field is not the binding

An earlier draft of this document claimed a fingerprint match proved the bytes
were the certified model. That was wrong, and the mechanism is recorded here so
it is not reintroduced. The oracle fingerprint `85a1925897161e9b` travels
*inside* the image, and the only digest it was checked against came from the
host. Altered tensor bytes that leave the fingerprint field intact and are
rehashed by the host pass both checks. An image cannot authenticate itself.

The fingerprint field stays useful as an early, specific diagnostic: a mismatch
names the wrong model immediately instead of reporting an opaque digest
difference. It is a convenience, never the authority.

### F1 obligations

F1 must emit exactly one canonical packed image and publish its length and
SHA-256, and the device build must compile those in. If the packer's output
changes for any reason, the device constant changes with it, and the two move
together under review.

**Both discharged.** `IMAGE.md` publishes the length and the SHA-256, and
`image_identity.json` beside it is the machine-readable copy from which the F2
gate generates the device header (length, SHA-256 and fingerprint). The F2
probe's netlist is byte-identical under wrong constants (`F2_FIT.md`); the
compiled-in comparison lives in `rtl/bitgpt_model_end_check.sv`, which the
same gate's MODEL_END arm synthesizes, routes and simulates with fault
injection in the MODEL_END suite, so the constants reach logic whose behaviour
the gate checks. The full-profile device build that includes it is F6's
`rtl/bitgpt_protocol_icepi_top.sv`, synthesized and routed for the
LFE5U-25F-6CABGA256 under the same gate (`F6_PROTOCOL.md`), and F7 loaded it
onto the part. The identity file is tracked and reviewed, never a build
output, and `tools/check_image.py` fails closed against it — which is what
makes the "move together under review" clause enforced, not merely asserted.
Note what that check is *for*: without it, an image whose 13 beta scales were
altered passes structural validation and reproduces the fingerprint, because
the beta scales are outside the fingerprint domain. The bullet below has
always said the fingerprint covers 39,584 of 39,597 values; the whole-image
digest is what covers the other 13.

A repack-survivable *supplement*, if the logic is affordable: have the device
unpack and recompute the FNV-1a-64 fingerprint over the canonical tensor
domain. It is a supplement and not a binding, for two reasons recorded here so
they are not forgotten again.

- **Its domain is incomplete.** `src/bitgpt_verify.c:179-183` fixes the scope in
  the pinned source: the 18 mutable tables only, and "the `*_beta` bitlinear
  scales are compile-time constants outside the mutation surface and are **NOT**
  hashed." Each of those 13 values scales the entire output of one BitLinear
  (`bitgpt_model.h:56,61`), so altering one changes every logit while leaving the
  fingerprint intact. The check would cover 39,584 of 39,597 values.
- **FNV-1a-64 is not cryptographic.** It resists accident, not intent. Against
  the mistaken or hostile host this section reasons about for the SHA-256
  domains, a 64-bit non-cryptographic hash offers no collision resistance.

It is therefore stronger only in the narrow sense of surviving a repack. F2
left logic headroom but instantiated no protocol hashing, so it neither
adopted nor priced this optional supplement. F6 **did not adopt it**: the
device-pinned SHA-256 is mandatory either way, is the only check covering the
beta scales, and adding a second weaker digest over an incomplete domain would
have bought no coverage the first does not already have. The decision is
recorded so the supplement is not proposed again as though it were open; a
later phase may still adopt it, but only alongside the SHA-256, never in place
of it.

## 5. Operation and width encoding

Protocol operation codes are their own namespace and are **not** model token
IDs:

| Code | Operation | Model token ID |
| --- | --- | --- |
| `0x20` | AND | 4 |
| `0x21` | OR | 5 |
| `0x22` | XOR | 6 |
| `0x23` | ADD | 10 |
| `0x24` | SUB | 11 |

The token IDs are `M_OP_IDS` in the model header. The device maps code to
token ID internally and **must reject a raw token ID**, so the protocol cannot
be used to drive the model outside its certified operation set.

The codes start at `0x20` for exactly that reason. An earlier version of this
document numbered them 0 to 4 and made the same rejection claim, which was
false: `M_OP_IDS` is `{4, 5, 6, 10, 11}`, so raw token ID 4 collided with
protocol code 4, and a host sending the raw AND token would have silently
executed SUB. No contiguous range starting at zero can avoid that, because 4 is
itself a token ID. Disjointness has to be built into the encoding, and `0x20`
through `0x24` is disjoint from every value in `M_OP_IDS`, so all five raw token
IDs now answer `ERR_BAD_OP`. This is a wire-encoding choice made before any RTL
exists; it costs nothing and it is what makes the rejection claim true rather
than aspirational.

Width is one byte, valid range 1 to 64. Zero and anything above 64 are errors.
The certificate covers every positive width; the battery covers 8, 16, 32, 48,
and 64. Widths outside the battery are certified but not battery-tested, and a
host must not present them as tested.

Operands are **fixed width**: eight big-endian bytes each, both sent inside
the `RUN` frame. Streaming was rejected for this version because 64 bits is the
maximum width, both operands fit in one frame with the whole command, and
fixed width removes all partial-operand state. A future version needing wider
operands adds a new message type rather than overloading `RUN`.

Bits at or above `width` must be zero. The device rejects a violation with
`ERR_OPERAND_RANGE`. This is deliberately stricter than the C oracle, which
ignores high bits; silently masking would hide host bugs.

## 6. Device states

| Value | State | Meaning |
| --- | --- | --- |
| 0 | `IDLE` | no model |
| 1 | `LOADING` | `MODEL_BEGIN` accepted, chunks arriving |
| 2 | `READY` | model verified, will accept `RUN` |
| 3 | `RUNNING` | an operation is in progress |
| 4 | `FAULT` | arithmetic contract violated; `STATUS`, `RESET`, and a repeated `RUN` replaying the stored `ERR_INTERNAL` are the useful commands |

## 7. Messages

### Host to device

| Type | Name | Payload | Bytes |
| --- | --- | --- | --- |
| `0x01` | `HELLO` | major(1), minor(1) | 2 |
| `0x02` | `MODEL_BEGIN` | image length(4), SHA-256(32) | 36 |
| `0x03` | `MODEL_CHUNK` | offset(4), data(1..246) | 5..250 |
| `0x04` | `MODEL_END` | none | 0 |
| `0x05` | `RUN` | `run_id`(4), op(1), width(1), a(8), b(8) | 22 |
| `0x06` | `STATUS` | none | 0 |
| `0x07` | `RESET` | none | 0 |
| `0x08` | `ABORT` | target `run_id`(4) | 4 |

### Device to host

| Type | Name | Payload | Bytes |
| --- | --- | --- | --- |
| `0x81` | `HELLO_ACK` | major(1), minor(1), build id(8), expected fingerprint(8), expected image length(4), expected image SHA-256(32), max chunk data(2), clock Hz(4), baud(4) | 64 |
| `0x82` | `ACK` | none | 0 |
| `0x83` | `RESULT` | `run_id`(4), op(1), width(1), flags(1), result(8), tokens(4), cycles(8) | 27 |
| `0x84` | `STATUS_REP` | state(1), model loaded(1), bytes received(4), image hash(32), token index(4), `run_id`(4), outcome(1) | 47 |
| `0x85` | `ERR` | code(1), detail(2), `run_id`(4) | 7 |
| `0x86` | `BUSY` | token index(4) | 4 |

`RESULT` carries the cycle count so simulator and hardware can be compared
directly, and `tokens` so a host can confirm it received `1 + 3 * width` tokens
of work. F6 made the first half of that comparison — the protocol layer's
`cycles` against the engine's own count, agreeing to `handshake_k = 2`
(`F6_PROTOCOL.md`); F7 made the second on silicon (`F7_SILICON.md`).

`flags` bit 0 is **`REPLAYED`**: set when this `RESULT` was served from the
replay slot rather than produced by an operation that just ran.

`flags` bit 1 is **`LN_DEGENERATE`**: set when the operation presented
`fp_inv_sqrt` a nonpositive argument at least once. It is a **non-fatal
diagnostic** and changes nothing about the frame it rides on — the `result`
field still carries the value the oracle produces for those operands, because
the oracle's `fp_inv_sqrt` returns zero for nonpositive input and the pipeline
continues. The `ERR` detail subsection below gives the full reasoning and the
three arithmetic boundaries that can raise it. A host that ignores this bit still receives a
correct answer, which is the property that lets the device report the condition
without breaking parity. A replayed `RESULT` carries the bit its stored original
carried, so `REPLAYED` and `LN_DEGENERATE` are independent.

`REPLAYED` exists because a replayed `RESULT` is otherwise byte-identical to a
fresh one, `cycles` included, and `cycles` is exactly the quantity F6 compared
against the engine and F7 compared against hardware. Without it a host that reused a `SEQ` — a restarted harness
replaying its vector list from the top is the obvious case, and it involves no
packet loss at all — would record a stored cycle count as a hardware
measurement.

Bits 2 to 7 are reserved, sent zero, and ignored on receipt.

**Any consumer of `cycles` must reject a `RESULT` with `REPLAYED` set.** A host
that wants a fresh execution of operands it has already run must issue a new
`run_id`, which makes the frame a new transaction by the rule in section 8.

### `run_id`

`run_id` is a 32-bit host-chosen transaction nonce, distinct from `SEQ`. `SEQ`
identifies a *frame* for transport deduplication and is one byte, so it wraps
every 256 commands; `run_id` identifies a *transaction* and must not be reused
for a different computation within a session. Zero is reserved and means "no
transaction", which is what a device reports before its first `RUN`.

It appears in `RUN`, is targeted by `ABORT`, and is echoed in `RESULT`,
`STATUS_REP`, and `ERR`. `ACK` carries no payload and does not need it: `ACK` is
generic across every command and the frame header already echoes the `SEQ` of
the command being acknowledged, so the host can always attribute it. The three
messages that do carry it are the ones that can arrive *later* than the command
they answer — a terminal `RESULT` or `ERR_INTERNAL` for a multi-second
operation, or a `STATUS_REP` the host uses to resynchronize after losing track
entirely. `ERR` carries `run_id` even though most errors have no transaction,
because `ERR_INTERNAL` is a terminal response and giving one error code a
different frame length would be worse than four spare bytes; errors with no
associated transaction send zero.

Four error codes name a `run_id` in the *request*, so "no associated
transaction" needs saying precisely for them. The rule is that the field never
names a transaction the device does not hold — it may coincide with the one the
host asked about, as it does for `ERR_RUN_ID_REUSE` — and the table below is
normative:

| Code | `run_id` in the `ERR` | Why |
| --- | --- | --- |
| `ERR_RUN_ID_REUSE` | the key's `run_id` | equal to the repeat's by definition; the mismatch is in the other key fields |
| `ERR_RUN_ENDED` | the key's `run_id` | the transaction exists and terminated; the host is being told which one |
| `ERR_NO_RUN` | zero | the device holds no transaction matching the target; echoing the target would name one that does not exist |
| `ERR_BAD_RUN_ID` | zero | the named `run_id` was zero, so echoing it and sending zero coincide |

An earlier version left the first three to be inferred from "errors with no
associated transaction send zero", which does not settle them: `ERR_RUN_ENDED`
and `ERR_RUN_ID_REUSE` *do* have an associated transaction, and `ERR_NO_RUN`
arrives in answer to a frame that named one.

`STATUS_REP`'s `outcome` byte reports the replay slot's outcome, so a host that
has lost every reply can recover the state of the current transaction without
starting work. The encoding is:

| Value | Outcome | Slot |
| --- | --- | --- |
| `0x00` | `EMPTY` | no transaction; `run_id` reads zero |
| `0x01` | `PENDING` | accepted, still `RUNNING` |
| `0x02` | `RESULT` | terminal `RESULT` stored |
| `0x03` | `ERR_INTERNAL` | terminal `ERR_INTERNAL` stored, subcode retained |
| `0x04` | `ABORTED` | abandoned by an accepted `ABORT`, no terminal response |

`EMPTY` is the power-on and post-`RESET` value and is why the enumeration needs
five entries rather than the four section 8 names: "no transaction yet" is a
state a resynchronizing host must be able to read, and it is not the same as
`ABORTED`. Any other value is reserved and must not be sent.

This is a **separate namespace from the error codes** in section 9. Outcome
`0x03` is `ERR_INTERNAL`; error code `0x03` is `ERR_BAD_LENGTH`. They are never
carried in the same field — `outcome` appears only in `STATUS_REP`, and `code`
only in `ERR` — so the reuse is safe, but a device that shares one constant table
between them will report the wrong thing.

Fields that do not apply in the reported state carry **canonical** values rather
than undefined ones, so a host can compare `STATUS_REP` frames for equality:

| Field | When it does not apply | Value |
| --- | --- | --- |
| `token index` | outcome is not `PENDING` | zero |
| `run_id` | outcome is `EMPTY` | zero |
| `outcome` | — | always present; `EMPTY` when there is no slot |
| `image hash` | `IDLE` or `LOADING` — no complete digest exists | 32 zero bytes |
| `bytes received` | state is `IDLE` | zero |
| `model loaded` | — | 1 in `READY`, `RUNNING`, and `FAULT` with an image; else 0 |

A device must not leave stale values in these fields. Reporting the previous
transaction's `run_id` alongside `EMPTY` would let a host conclude a transaction
still exists that the device has already discarded.

**Both `image hash` and `bytes received` are determined in every state, and
neither costs a register beyond what `MEMORY.md` already charges.** An earlier
version of this section defined them only for their inapplicable cases and left
`READY`, `RUNNING`, and `FAULT` unstated, which is not a canonical value — it is
an omission, and two devices could disagree while both conforming.

- In `LOADING`, `bytes received` is the running count in the load-state register
  `MEMORY.md` charges from `LOADING` to `MODEL_END`, and `image hash` is 32 zero
  bytes: the digest is mid-stream and a partial chaining state is not a hash of
  anything. A host resuming a lost chunk needs the count, which is exactly what
  this pair gives it.
- In `READY`, `RUNNING`, and `FAULT` with an image, `bytes received` is the
  device-pinned image length and `image hash` is the device-pinned image digest.
  Both are immutable constants the device already holds for `HELLO_ACK`
  (`MEMORY.md`'s constants section), so reading them here adds no state.

The second bullet is sound only because `MODEL_END` has already compared the
computed digest against the pinned one and refused the load otherwise: past a
successful `MODEL_END` the two are *equal*, so reporting the pinned value
reports the computed one. This matters for implementers, because `MEMORY.md`
charges the SHA-256 chaining state as live in `LOADING` only and dead in
`READY`. A device that instead intends `STATUS_REP` to report a digest it still
holds in a register must extend that lifetime and add 32 bytes to the persistent
runtime total. Sourcing the field from the pinned constant is the cheaper
reading and the one this document specifies.

### `cycles`

`cycles` is a free-running count of the device's system-clock cycles —
50,000,000 Hz on the Icepi Zero build of section 1, which is the `clock_hz`
`HELLO_ACK` reports and the rate the pinned divisor 434 is derived from —
defined so that simulator and hardware are comparing the same interval:

- it is **reset to zero** on the cycle the device accepts the `RUN` — the same
  cycle that commits the transaction key and enters `RUNNING`, after validation
  and before the first token begins;
- it **increments on every clock** while the device is in `RUNNING`, whether or
  not the datapath advances, so memory stalls, arbitration, and pipeline drain
  are all included;
- it is **latched** on the cycle the terminal result becomes available, before
  the `RESULT` frame is serialized;
- it therefore **excludes** all transport: neither the inbound `RUN`, its `ACK`,
  nor the outbound `RESULT` is counted;
- servicing a `STATUS` or a rejected `ABORT` during `RUNNING` **is** counted,
  because those cycles are real cycles the operation waited through. A host
  comparing against simulation should not poll `STATUS` during a measured run;
- an aborted operation and an `ERR_INTERNAL` produce **no** `cycles` value at
  all, since neither produces a `RESULT`.

Stated as an interval, the count is **half-open**: `cycles` is the number of
rising edges in `[start, end)`, where `start` is the edge that commits the key
and enters `RUNNING`, and `end` is the edge on which the terminal result becomes
available. The committing edge is counted; the latching edge is not. So a
hypothetical operation whose result were available on the very next edge reports
`cycles == 1`, not 0 or 2. This is stated explicitly because "reset on the first
cycle and latch on the last" admits both endpoints being included, both excluded,
or either one, and the resulting off-by-one would have appeared at F6 as a
permanent one-cycle disagreement that neither side could localize. It did not:
the measured difference is exactly `handshake_k = 2` at every width, one cycle
at each end, and it is a property of the protocol wrapper rather than of the
convention (`F6_PROTOCOL.md`).

The counter is 64 bits, which at 50 MHz does not wrap in any practical session
— 2^64 / 5×10^7 is about 1.17×10^10 seconds, some 370 years — so no wrap rule is
needed. F6 compared this field against the simulator's cycle count for the same
`run_id`, under the same half-open convention, and found them to differ by
exactly two cycles, one at each end: `handshake_k = 2` (`F6_PROTOCOL.md`).

### `ERR` detail

`detail` is two bytes, big-endian, and its meaning is per code:

| Code | `detail` |
| --- | --- |
| `ERR_BAD_LENGTH` | the `LEN` actually received |
| `ERR_BAD_OFFSET` | low 16 bits of the offset the device expected next |
| `ERR_BAD_TYPE` | the unknown `TYPE`, zero-extended |
| `ERR_BAD_OP` | the rejected operation code, zero-extended |
| `ERR_BAD_WIDTH` | the rejected width, zero-extended |
| `ERR_INTERNAL` | the subcode below |
| every other code | **zero** |

Sending zero where the table says zero is mandatory, not conventional: a host
must be able to compare the whole frame byte for byte when deduplicating a
retransmitted error, and a device that leaked stale register contents into
`detail` would defeat that. Receivers ignore `detail` for codes whose entry is
zero.

`ERR_INTERNAL` subcodes, which are the only values the host can act on:

| Subcode | Meaning |
| --- | --- |
| `0x0001` | `fp_div` or `fp_w_divs` called with a zero divisor |
| `0x0002` | **withdrawn — never sent.** Reserved so the remaining subcodes keep their values; see below |
| `0x0003` | quantizer scale `s` computed as zero |
| `0x0004` | attention softmax denominator computed as zero |
| `0x0005` | model image read outside its allocation |
| `0x0006` | token index exceeded `3 * width` |
| `0x00FF` | unspecified internal contract violation |

The registry is closed for version 1.0: a device must not invent subcodes, and
an unrecognized subcode is reported to the operator verbatim rather than
interpreted.

**`0x0006` bounds the token index, not the token count.** `run_op` at
`include/bitgpt_model.h:129-141` emits the `OP` token at index 0 and then, for
each bit `i` below `width`, tokens at `1 + 3 * i`, `2 + 3 * i`, and `3 + 3 * i`.
The last of those, at `i == width - 1`, is index `3 * width`, so the largest
valid index is `3 * width` and the token *count* is `1 + 3 * width`. An earlier
version of this row used the count as the bound, which would have let a
conforming device run one token past the end of the stream before faulting.

**`0x0002` is reserved and must not signal a nonpositive inverse-sqrt input.**
The canonical oracle defines that input: `fp_inv_sqrt` at
`include/fp_math.h:658-659` opens with `if (x <= 0) return 0;`, and the oracle
multiplies by that zero and finishes the token with a defined answer.
The required Q16.48 profile reproduces that behavior, including wraparound
and degenerate intermediate values. `PORTING_GUIDE.md`, "Required behavior",
and `docs/ORACLE_SEMANTICS.md` define the numeric conformance boundary.
Numeric vectors require RTL bit equality to the oracle on these inputs.
A device that emits no `RESULT` where the oracle emits one fails conformance.
Replacing that result with a detectable refusal does not preserve parity.
The advisory flag described below provides observability without changing
the answer, command completion or protocol state.
No new runtime guard may alter a defined oracle result in this profile.

**The rule is therefore: return zero and continue, exactly as the oracle does.**
The `fp_inv_sqrt` block returns zero for nonpositive input, the multiply
consumes it, the token completes, and the `RESULT` is emitted with the value the
oracle would produce. No fault, no state change, no `FAULT` transition. F3
pins this with four directed vectors (`F3_ENGINE.md`: `ln/narrowing_wrap`,
`ln/narrowing_wrap_neg`, `ln/var_eps_wrap`, `ln/var_eps_wrap_affine`), whose
engine outputs and `cmd_degenerate` flag must both match the oracle.

**Observability is preserved without touching the arithmetic**, through
`RESULT`'s `flags` bit 1, `LN_DEGENERATE`, defined in section 7. The device sets
it on any `RESULT` whose operation presented `fp_inv_sqrt` a nonpositive
argument at least once. The bit is advisory: it does not alter the result value,
does not change any state, and a host that ignores it still receives the
oracle's answer. This is what a diagnostic for this condition may cost — one
reserved bit — and it is the only cost the parity contract permits.

**The mechanism is broader than a 128-bit accumulator wrap, which is what the
previous version claimed.** `layernorm` at `include/bitgpt_model.h:24-36`
computes `var` as `fp_w_to_i64(fp_w_asr(fp_w_divs(ss, n), FP_PRECISION))` and
then `fp_inv_sqrt(var + EPS)`. There are **three** independent boundaries, and
F3 carries a directed vector at each (`F3_ENGINE.md`: `ln/extremes_alternating`
for the first, the four degenerate vectors for the second and third):

1. **`ss` wraps in 128 bits.** The sum of squares accumulates under modulo
   semantics, and `docs/ORACLE_SEMANTICS.md` records that the wide helpers wrap
   rather than saturate. This is the one the previous version named.
2. **`fp_w_to_i64` narrows to the low 64 bits, unchecked** — the same
   truncation that produces the nine `s == 0` values for `fp_div`. A variance
   that is perfectly well-formed in 128 bits can emerge negative from this
   narrowing alone, with `ss` nowhere near `2^127`.
3. **`var + EPS` itself can wrap**, since `EPS` is added after the narrowing.

Boundary 2 has a worked witness, which is why the "sum of squares cannot be
negative" argument fails. Take `n = 32` with sixteen elements at `+A` and
sixteen at `-A`, where `A = 5 * 2^54` — Q16.48 for `320.0`, an unremarkable
activation magnitude. Then `mean = 0` and

    ss                  = 32 * A^2 = 25 * 2^113      (< 2^127, no wide wrap)
    ss / n              = 25 * 2^108
    >> FP_PRECISION     = 25 * 2^60
    low 64 bits, signed = -7 * 2^60
    var + EPS           = -8,070,450,529,433,179,065  (nonpositive)

so `fp_inv_sqrt` receives a negative argument with no 128-bit wrap anywhere.
**Reachability remains open** — whether real LayerNorm inputs at some layer
reach magnitudes like these is a question about model traces that no one has
answered — but the condition can no longer be argued away on the grounds that
variance is a sum of squares. It is the narrowing, not the accumulation, that
does the damage.

**`0x0003` stands on firmer ground than the LayerNorm condition above, and for
an instructive reason.** `docs/ORACLE_SEMANTICS.md` puts division by zero
outside the arithmetic contract, and `AMAX_MIN` does floor the *divisor*, so
`fp_div` is never asked to divide by zero — which is what `0x0001` guards. It
does **not** follow that `s` is nonzero. `s` is the low 64 bits of a 128-bit
quotient, and `docs/ORACLE_SEMANTICS.md` now enumerates every `amax` at or
above `AMAX_MIN` at which that quotient wraps to zero, along with the wider
band over which it wraps to an arbitrary nonzero value. An earlier version of
this document stated the divisor fact and the quotient fact as one. They are
separate, and the second was never established.

**There are nine such values, not one.** `s == 0` exactly when the true
quotient `127 * 2^96 / amax` is a multiple of `2^64`, which happens exactly
when `amax` divides `127 * 2^32`. Nine of those divisors are at or above
`AMAX_MIN`: `127 * 2^k` for `k` from 25 through 32, and `2^32` alone. They
span 1.514× to 193.787× `AMAX_MIN`, so they are not clustered at one end of
the range and a test at the largest of them exercises none of the other eight.
`docs/ORACLE_SEMANTICS.md` tabulates all nine with their Q16.48 values. An
earlier version of this section named only `127 * 2^32`, the largest, and
called it "the exact `amax`" — which would have sent F3 to write one directed
vector where nine were owed.

So `0x0003`'s trigger condition is known exactly, as a finite set rather than a
threshold; what is unknown is whether the model's LayerNorm output ever reaches
any member of it. That is the same open question as for the
degenerate-`fp_inv_sqrt` condition, but with concrete values to test rather than
an argument to check. F3 tests all nine as directed vectors
(`quant/scale_zero0..8`, each a fault) and reports that over its 390-token
lockstep stream neither condition occurred, which is an observation about that
stream, not a proof about the model. The two differ in what they cost if reached: the LayerNorm
condition has a defined oracle answer the device must reproduce, so it is a
parity obligation and not a fault, while `0x0003` remains a reportable fault.

Two consequences for implementers. **A named condition always outranks the
generic one**, and `0x0001` is the generic one. Both `0x0003` and `0x0004`
describe a zero divisor that `0x0001` would also match, so without a stated rule
a device could report either and two conforming devices could disagree:

| Divisor that is zero | Subcode | Not |
| --- | --- | --- |
| the quantizer scale `s`, in `scale = fp_div(beta, s)` | `0x0003` | `0x0001` |
| the attention softmax denominator, in `fp_div(sc[n], sum)` | `0x0004` | `0x0001` |
| any other zero divisor reaching `fp_div` or `fp_w_divs` | `0x0001` | — |

`0x0001` is what remains after every named condition has been excluded. The
ordering matters because the host acts on the difference: `0x0003` and `0x0004`
each name the quantity that failed and point at a specific stage, while
`0x0001` says only that some division was malformed. An earlier version of this
section stated the rule for `0x0003` alone and left `0x0004` overlapping
`0x0001` with no precedence at all.

And a device must detect `s == 0` by testing `s`, not by testing `amax` against
`AMAX_MIN` — the floor holds while `s` is zero, so an `amax`-based check reports
nothing.

`STATUS_REP`'s `image hash` and `bytes received` are the recovery path for a
lost chunk, and the canonical-value table in the `STATUS_REP` subsection above
fixes what each carries in each of the five states — including in `LOADING`, where `bytes received`
tells the host exactly where to resume.

## 8. Sequences

### Command by state

Every cell is defined. There are no implicit transitions.

**The table assumes a well-formed frame and a set negotiation latch.** Those two
conditions sit at steps 1 through 4 of section 9's precedence list, ahead of
everything this table decides. A malformed frame is discarded with no reply and
never reaches these cells; and while the latch is clear, every command except the
three named below answers `ERR_NOT_NEGOTIATED` regardless of state, so those rows
are read only once negotiation has succeeded. Section 9 is the authority wherever
this table and the precedence list could be read differently.

| Command | `IDLE` | `LOADING` | `READY` | `RUNNING` | `FAULT` |
| --- | --- | --- | --- | --- | --- |
| `HELLO`, major matches | `HELLO_ACK` | `HELLO_ACK` | `HELLO_ACK` | `HELLO_ACK` | `HELLO_ACK` |
| `HELLO`, major differs | `ERR_VERSION` | `ERR_VERSION` | `ERR_VERSION` | `ERR_VERSION` | `ERR_VERSION` |
| `STATUS` | `STATUS_REP` | `STATUS_REP` | `STATUS_REP` | `STATUS_REP` | `STATUS_REP` |
| `RESET` | `ACK`, stays `IDLE` | `ACK`, to `IDLE` | `ACK`, to `IDLE` | `ACK`, to `IDLE`, no terminal response | `ACK`, to `IDLE` |
| `MODEL_BEGIN`, declared length correct | `ACK`, to `LOADING` | `ACK`, restarts load | `ACK`, discards model, to `LOADING` | `BUSY` | `ERR_BAD_STATE` |
| `MODEL_BEGIN`, declared length wrong | `ERR_IMAGE_IDENTITY`, no change | `ERR_IMAGE_IDENTITY`, no change | `ERR_IMAGE_IDENTITY`, no change | `BUSY` | `ERR_BAD_STATE` |
| `MODEL_CHUNK` | `ERR_BAD_STATE` | `ACK`, stays `LOADING`; recoverable `ERR`, stays `LOADING`; `ERR_IMAGE_LENGTH`, to `IDLE` | `ERR_BAD_STATE` | `BUSY` | `ERR_BAD_STATE` |
| `MODEL_END` | `ERR_BAD_STATE` | `ACK`, to `READY`, or an `ERR`, to `IDLE` | `ACK`, idempotent | `BUSY` | `ERR_BAD_STATE` |
| `RUN`, `run_id` zero | `ERR_BAD_RUN_ID` | `ERR_BAD_RUN_ID` | `ERR_BAD_RUN_ID` | `ERR_BAD_RUN_ID` | `ERR_BAD_RUN_ID` |
| `RUN`, new `run_id` | `ERR_BAD_STATE` | `ERR_BAD_STATE` | `ACK`, to `RUNNING`; or a validation `ERR`, stays `READY` | `BUSY` | `ERR_BAD_STATE` |
| `RUN`, repeat, key fields differ | unreachable, slot empty | unreachable, slot empty | `ERR_RUN_ID_REUSE` | `ERR_RUN_ID_REUSE` | `ERR_RUN_ID_REUSE` |
| `RUN`, repeat, key fields match | unreachable, slot empty | unreachable, slot empty | replay the stored `RESULT`, or `ACK` if the outcome is `ABORTED` | `ACK`, no new operation | replay the stored `ERR_INTERNAL` |
| `ABORT`, target zero | `ERR_BAD_RUN_ID` | `ERR_BAD_RUN_ID` | `ERR_BAD_RUN_ID` | `ERR_BAD_RUN_ID` | `ERR_BAD_RUN_ID` |
| `ABORT`, target nonzero | `ERR_NO_RUN` | `ERR_NO_RUN` | by target, below | `ACK`, to `READY`, if the target matches; else by target | by target, below |

`HELLO`, `STATUS`, and `RESET` are always *answered*, in every state and
whether or not the negotiation latch is set. `BUSY` applies only to the four
commands that would change model or run state during `RUNNING`. `FAULT` is left
only by `RESET`.

Four commands occupy more than one row. `HELLO` and `MODEL_BEGIN` take two each
because each has two normative responses, and an earlier version of this table
gave only the accepting one — which contradicted the text elsewhere in this
document that specifies the rejecting one. A single-response row for either
command is an error, not a shorthand.

`RUN` takes four rows and `ABORT` two, because **part of what decides their
reply is resolved at step 5 of section 9's precedence list, before the state
check at step 6.** Only the part settled at step 5 is uniform across the five
columns, and it is worth being exact about which rows those are:

| Row | Uniform across states? |
| --- | --- |
| `RUN`, `run_id` zero | yes — `ERR_BAD_RUN_ID` in `RUNNING` rather than `BUSY` |
| `ABORT`, target zero | yes — `ERR_BAD_RUN_ID`, never `ERR_NO_RUN` |
| `RUN`, repeat, key fields differ | yes wherever reachable — `ERR_RUN_ID_REUSE` in `FAULT` rather than `ERR_BAD_STATE` |
| `RUN`, new `run_id` | **no** — `ACK`, `BUSY`, or `ERR_BAD_STATE` by state |
| `RUN`, repeat, key fields match | **no** — the reply follows the slot outcome, which the state fixes |
| `ABORT`, target nonzero | **no** — by state, then by target |

An earlier version of this paragraph said the rows "read the same across every
column", which is true of the first two, true of the third only wherever it is
reachable — its `IDLE` and `LOADING` cells hold no reply at all — and false of
the last three. Zero-ID rejection is uniform because it needs nothing but the
frame; reuse rejection is uniform wherever a slot key exists to differ from;
everything else these two commands do still depends on state or on the slot. An earlier version of this table collapsed `RUN`
into two rows and `ABORT` into one, which lost the zero cases entirely and made
the `ABORT` row contradict the `ABORT` targeting subsection's own statement that
a zero target never reaches its table.

**Neither `HELLO` row changes the device state.** A mismatched major answers
`ERR_VERSION` and clears the negotiation latch; a matching major answers
`HELLO_ACK` and sets it. The latch is not one of section 6's five states, so
`IDLE`, `LOADING`, `READY`, `RUNNING`, and `FAULT` are unaffected either way,
and a `HELLO` never disturbs a load in progress or a completed one. Section 13
gives the reasoning.

**The rejecting `MODEL_BEGIN` row changes nothing at all**, as the model-load
section below states positively: not the state, not the image memory, not the
digest, not the replay slot. Note the precedence in the `RUNNING` and `FAULT`
columns: state is checked before payload, so a `MODEL_BEGIN` with a wrong
declared length answers `BUSY` or `ERR_BAD_STATE` there rather than
`ERR_IMAGE_IDENTITY`. Section 9's precedence list is the authority.

**The two "unreachable" cells are unreachable, not undefined.** The slot is
emptied by `RESET` and by any `MODEL_BEGIN` that discards the model, and `IDLE`
and `LOADING` are entered only through one of those two paths, from power-on, or
by a failed load falling back from `LOADING` — `MODEL_CHUNK`'s fatal length
error or `MODEL_END`'s failure — which cannot refill a slot it found empty.
So in both of those states the key holds `run_id` zero, and a `RUN` carrying
zero is already answered `ERR_BAD_RUN_ID` by the row above — no `RUN` that
survives to identity matching can match an empty key. A device may implement
those cells as `ERR_BAD_STATE`, which is what an earlier version of this table
specified for them; nothing observable depends on the choice, because no host
can construct a frame that lands there. The repeat rows are reachable only in
`READY`, `RUNNING`, and `FAULT`.

The reply in each reachable repeat cell is fixed by the outcome table in the
`RUN` transaction identity subsection below, and the outcome that can be in the
slot is fixed by the state: `RESULT` or `ABORTED` in `READY`, `PENDING` in
`RUNNING`, `ERR_INTERNAL` in `FAULT`. The `ABORTED` case is why the `READY`
cell names two replies — **an aborted transaction has no terminal response to
replay**, so its repeat answers a bare `ACK`. An earlier version of this row
said "replay terminal response" across the whole cell, which promised a frame
the device does not hold.

A `RUN` in `READY` that fails the section 5 checks answers `ERR_BAD_OP`,
`ERR_BAD_WIDTH`, or `ERR_OPERAND_RANGE`, stays in `READY`, and **does not touch
the replay slot**. A rejected `RUN` is not an accepted transaction and never
becomes replayable.

A `MODEL_CHUNK` error is recoverable unless it proves the transfer is wrong:
`ERR_BAD_OFFSET` and `ERR_BAD_LENGTH` leave the device in `LOADING` so the host
can resynchronize with `STATUS` and resume, while `ERR_IMAGE_LENGTH` means the
chunk overruns the declared length, which no resend can repair, so the model is
discarded and the state becomes `IDLE`.

### `RUN` transaction identity

The device holds exactly one **replay slot**, which starts empty and has two
parts, both inventoried in `MEMORY.md`:

- the **transaction key** — the accepted `RUN`'s `run_id`, `op`, `width`, `a`,
  and `b`. These are the same 22 bytes of `RUN` parameter registers the
  operation itself reads, retained after it ends rather than released; the key
  and the live parameters are one copy, not two.
- the **outcome** — one of `PENDING`, `RESULT`, `ERR_INTERNAL`, or `ABORTED`,
  and for the middle two the stored terminal payload.

Identity is the `run_id` alone. A `RUN` whose `run_id` equals the key is a
**repeat**; any other `run_id` is a new transaction. The remaining key fields
are retained as a **consistency check**, not as part of the identity: a repeat
whose `op`, `width`, `a`, or `b` differs from the key is a host error and
answers `ERR_RUN_ID_REUSE` without running anything and without disturbing the
slot. Replaying a stored result for operands the host did not ask about would be
the worst available failure, so the device refuses instead of guessing.

**`run_id` zero is rejected, not merely reserved.** Zero is the "no transaction"
value the key holds before any `RUN` is accepted and after `RESET`. A `RUN`
carrying `run_id == 0` therefore answers `ERR_BAD_RUN_ID` and starts nothing.
This is checked at step 5 of the precedence list in section 9, **before** any
transaction or replay matching, because a zero `run_id` would otherwise compare
equal to the empty key and be treated as a repeat of a transaction that never
existed — replaying an empty slot or, worse, matching the `PENDING` row. A host
that wraps its counter must skip zero. Reserving a value without rejecting it
leaves the reservation unenforced, which is how it read before.

**The originating `SEQ` is retained with the transaction.** Section 2 requires
every device frame to echo the `SEQ` of the command it answers, and a `RUN`'s
terminal response is emitted seconds later. The generic last-`SEQ` register
cannot serve: `STATUS` is explicitly permitted during `RUNNING` and overwrites
it, so a `RESULT` would echo the `SEQ` of a poll rather than of the `RUN` that
produced it. The transaction therefore carries a one-byte **`run_seq`**, latched
when the `RUN` is accepted and held for the life of the slot. `MEMORY.md`
inventories it.

`run_seq` is echoed **exactly once**: by the original, delayed terminal
`RESULT` or `ERR_INTERNAL`, which is the frame that answers the `RUN` itself. A
*replayed* terminal response echoes the `SEQ` of the repeat that requested it,
because that frame answers the repeat and section 2's echo rule applies to it
like any other. An earlier version of this paragraph said `run_seq` was echoed
"by every replay" and then said replays echo the repeat's `SEQ`, which cannot
both hold. The second is correct. `run_seq` exists so that the one response
arriving seconds after its command, with polls interleaved, carries the right
echo at the **`SEQ` layer**. It is not unsolicited — it answers the `RUN` — and
it is not uncorrelatable: it carries `run_id`, which identifies the transaction
unambiguously and is precisely why that field exists. An earlier version of this
paragraph called it both, which overstated the case for `run_seq`. The narrower
and true justification is that section 2 requires *every* device frame to echo
the `SEQ` of the command it answers, and the generic last-`SEQ` register cannot
supply it here; a host could correlate the frame by `run_id` regardless, but the
device would still be violating the echo rule.

`SEQ` cannot carry this identity, which is why `run_id` exists. `SEQ` is one
byte and wraps every 256 commands, so a delayed frame naming a `SEQ` can be
matched by an unrelated later transaction. More importantly, `SEQ` is a
transport-layer field the host must advance on every new command, so after an
abort the host has no way to say "run this again" — the bytes of a deliberate
rerun and the bytes of a stale retransmission would be indistinguishable. A
separate nonce lets the host state its intent: same `run_id` means "answer me
again", a new `run_id` means "run it again".

`RUN` is therefore idempotent under repeat wherever the transaction still
exists:

| Outcome in the slot | Reply to a repeated `run_id` | Operations started |
| --- | --- | --- |
| `PENDING`, still `RUNNING` | `ACK` | none |
| `RESULT` | the stored `RESULT`, with `REPLAYED` set | none |
| `ERR_INTERNAL` | the stored `ERR_INTERNAL`, subcode included | none |
| `ABORTED` | `ACK` | none |

Every row starts nothing. An earlier version of this document had the `ABORTED`
row *restart* the operation, on the reasoning that a host which abandoned a run
and then re-sent it wants it run. That was wrong twice over. It contradicted this
document's own host obligation to treat a rerun as a new command, and it made a
retransmitted `ABORT` racing a retransmitted `RUN` able to start real work the
host never asked for. A rerun after an abort is a new transaction and takes a new
`run_id`; the repeat path is now unconditionally side-effect free.

Replay of a lost `ERR_INTERNAL` is the only way a host recovers a fault subcode,
which `RESET` would otherwise destroy.

**Slot lifetime.** The slot is overwritten when a new `RUN` is accepted. Its
outcome becomes `ABORTED` on an **accepted** `ABORT`, and the key is retained so
a repeated `ABORT` can still be recognized. The slot is emptied entirely by
`RESET` and by any `MODEL_BEGIN` that discards the model, since a result
computed by a different model must never be replayable.

An `ABORT` that is *answered with an error* is not an accepted `ABORT` and
changes nothing — not the slot, not the state. This matters most in `FAULT`,
where a rule that cleared the slot on any `ABORT` would destroy the
`ERR_INTERNAL` subcode that the host is in `FAULT` to retrieve.

### `ABORT` targeting

`ABORT` carries the `run_id` of the transaction it means to abort. An `ABORT`
without a target could not be retransmitted safely: a duplicate delayed past the
end of one operation would abort whatever unrelated operation happened to be
running when it arrived. Targeting `SEQ` would only narrow that window rather
than close it, since `SEQ` is reused every 256 commands and a rerun after an
abort reuses it immediately.

| Condition | Reply | Effect |
| --- | --- | --- |
| `RUNNING`, target equals the key `run_id` | `ACK`, to `READY` | operation abandoned, outcome `ABORTED`, no terminal response |
| target equals the key `run_id`, outcome already `ABORTED` | `ACK` | none; this is the idempotent repeat |
| target equals the key `run_id`, outcome `RESULT` or `ERR_INTERNAL` | `ERR_RUN_ENDED` | none |
| any other case, including an empty slot | `ERR_NO_RUN` | none |

A target of `run_id` zero never reaches this table: it answers `ERR_BAD_RUN_ID`
at step 5 of section 9's precedence list, before any target matching. That is
the whole reason the zero check precedes identity — an empty slot holds `run_id`
zero, so a zero target would otherwise match it and be answered as though the
device had abandoned a transaction it never had.

The third row is what makes the abort/completion race decidable. `ERR_NO_RUN`
alone could not distinguish "your abort already succeeded" from "that operation
finished" from "I have never heard of that `SEQ`", and a host that guessed wrong
would either wait out a terminal-response timeout for a response that will never
come, or retransmit a `RUN` and start seconds of real work while trying to
*diagnose*. With `ERR_RUN_ENDED` the host learns the operation terminated and
retransmits the `RUN` to replay its stored response.

**Host obligations.**

- Advance `SEQ` for every **new** command, as section 2 intends. A
  retransmission is not a new command: it reuses the original `SEQ` and is sent
  byte for byte, which is what makes it recognizable as a repeat at the
  transport layer.
- Choose a fresh `run_id` for every computation the host wants *executed*,
  including a rerun of operands it has run before and a rerun after an abort.
  Reuse a `run_id` only to ask for the same transaction's answer again, and
  then send the whole `RUN` byte for byte.
- Never reuse a `run_id` with different `op`, `width`, `a`, or `b`. While that
  `run_id` is still the slot's key, the device answers `ERR_RUN_ID_REUSE` and
  runs nothing; once a later transaction has replaced the key, the same reuse is
  indistinguishable from a new transaction and **executes**. The rule is
  host-side and load-bearing, not device-enforced history.
- A monotonic counter satisfies all of this. It need not be random or
  unpredictable; `run_id` is a correctness mechanism, not a security one.
- Treat a `RESULT` with `REPLAYED` set as evidence of a prior execution, never
  as a measurement of a new one.

### Stop and wait

The host keeps **at most one command outstanding**. It sends a command and waits
for that command's reply — or its timeout — before sending another. `RUN` is the
one exception, and only in a defined way: after its `ACK` the host may send
`STATUS`, `ABORT`, or `RESET` while the operation runs, and may retransmit the
`RUN` itself, but it may not begin an unrelated command.

This is not a performance note, it is what bounds device storage. The RX and TX
staging buffers in `MEMORY.md` are single frames, and the device has exactly one
replay slot; a host with several commands in flight could overrun both. It is
also what makes the argument above about stale frames finite: on a serial link
with one outstanding command, the only duplicates that exist are ones the host
chose to retransmit, and the only frames that can arrive after a later command
are ones the host sent after it.

A device that receives a new command while one is outstanding is not required to
detect it. The behavior is undefined in the sense that matters — the host is
outside the protocol — and the device may answer, ignore, or fault.

**TX contention during `RUNNING`.** The `RUN` exception is the one place where
the device can want the single TX buffer for two frames at once: a terminal
`RESULT` or `ERR_INTERNAL` can become available while a `STATUS_REP` for a poll
the host already sent is still being serialized. The rule is that **a frame that
has begun serialization always finishes**, and the terminal response follows it;
the device never interleaves, truncates, or drops the in-flight frame.

Nothing is lost by waiting. `cycles` latches when the result becomes available,
not when it is sent, so the delay does not appear in the measurement. The
terminal response is written to the replay slot at the same moment, so even if
the host's `STATUS` timeout fires and it stops listening, retransmitting the
`RUN` replays the stored response. The host-visible consequence is only that a
`STATUS_REP` may report `PENDING` for a transaction that completed microseconds
later, which is already true of any poll and is why `PENDING` is not a promise
that work remains.

### Bring-up

`HELLO`, then `HELLO_ACK`. The host checks the major version, then compares
its own packed image's length and SHA-256 against the device-pinned values in
`HELLO_ACK`. A mismatch means the host and the device build disagree about the
canonical image, and the host must stop rather than spend a transfer
discovering it at `MODEL_END`.

### Model load

`MODEL_BEGIN`, then `MODEL_CHUNK` at strictly ascending contiguous offsets
from zero, each answered by `ACK`, then `MODEL_END`.

**`MODEL_BEGIN` validates the declared length before accepting the load.** If
the declared length is not exactly the device-pinned image length, the device
answers `ERR_IMAGE_IDENTITY` and **changes nothing at all** — not the state, not
the image memory, not the digest, not the replay slot.

That "changes nothing" is stated positively because `MODEL_BEGIN` is legal from
`IDLE`, `LOADING`, and `READY`, and an earlier version of this document said only
that it "stays in `IDLE`", which left the other two undefined. From `IDLE` it
does not enter `LOADING`; from `LOADING` the load already in progress keeps its
offset and partial digest, and is neither restarted nor abandoned; from `READY`
the loaded, verified image survives. The alternative — letting a rejected
`MODEL_BEGIN` discard a good image — would make a single malformed frame a
denial of service against a device that is already working, which is a strictly
worse failure than making the host resend a correct `MODEL_BEGIN`. A command
rejected before it takes effect must not take effect.

The length check is step 7 of section 9's precedence list, which puts it *after*
the state check at step 6. So `ERR_IMAGE_IDENTITY` is the answer only in the
three states that accept `MODEL_BEGIN` at all; in `RUNNING` the answer is `BUSY`
and in `FAULT` it is `ERR_BAD_STATE`, whatever length was declared. Section 8's
matrix shows the same thing as two rows. Between them the command is
single-valued: one comparison against a device constant selects the response,
and no other device state participates.

This check used to live at `MODEL_END` as check 2 below, which was too late:
the only bound on chunk writes was the *host-declared* length, so a host
declaring a larger image was admitted to `LOADING` and could write past the end
of the canonical image allocation before anything rejected it. Validating a
length after using it to size writes is not validation. The `MODEL_END` check is
retained as a redundant assertion.

Every chunk bound is then computed in **widened arithmetic** and checked against
the **physical allocation**, not against a declared value.

`LEN` counts payload bytes only, and a `MODEL_CHUNK` payload is `offset`(4)
followed by the data, so the data length is:

```text
data_len      = LEN - 4
exclusive_end = offset + data_len
require         exclusive_end <= pinned_image_length
```

- `exclusive_end` is evaluated at 64 bits, so a 32-bit offset near `2^32`
  cannot wrap into a small in-range address;
- it must be less than or equal to the device-pinned image length, which after
  the check above is also the allocation size;
- `offset` must equal the expected next offset, so writes are contiguous and
  forward-only and no chunk can address arbitrary memory.

**The subtrahend is 4, not 5, and an earlier version of this document had it
wrong.** `LEN - 5` undercounts the data by one byte, which is not a rounding
error but a live off-by-one: the minimum chunk carries one data byte at
`LEN = 5`, so `offset + LEN - 5` evaluates to `offset`, and a chunk arriving at
`offset == pinned_image_length` satisfies `offset <= length` and is accepted.
The device then writes one byte at index `length` — immediately past the image
allocation. The bound was written as though `LEN` included the `TYPE` byte; it
does not, and the message table in section 7 is the authority: `RUN` is
`4+1+1+8+8 = 22`, payload fields only.

A device must perform the widened comparison even though the length check above
makes overflow unreachable through a conforming path. The two together are
cheap, and neither alone is a bound.

On `MODEL_END` the device checks, in order:

1. received length equals the declared length, else `ERR_IMAGE_LENGTH`;
2. declared length equals the device-pinned length, else `ERR_IMAGE_IDENTITY`;
3. the image's fingerprint field equals the device's expected fingerprint,
   else `ERR_FINGERPRINT`;
4. the computed digest equals the host-declared digest, else `ERR_IMAGE_HASH`;
5. the computed digest equals the **device-pinned** digest, else
   `ERR_IMAGE_IDENTITY`.

Check 5 is the binding, and it is necessary and sufficient **for image
identity**: it establishes that the bytes resident in the device equal the
canonical packed image, and nothing beyond that. It does **not** establish that
the device *computes* the certified function. F3 to F7 test that on finite
vectors; F6 built that RTL and F7 ran it on the part (`F7_SILICON.md`). A
digest over weights cannot transfer a behavioral certificate to hardware.

The check rests on three assumptions, none of which the protocol can enforce:
SHA-256 collision resistance, a correct RTL SHA-256, and a device build whose
pinned constants are the ones review approved. It is defeated by anything able
to alter the device build. It is not defeated by any host.

Checks 1 through 4 are fast, specific diagnostics that name the likely cause
before the opaque digest comparison reports one. Passing 1 through 4 while
failing 5 is possible and must still be rejected.

Success answers `ACK` and the state becomes `READY`. Any failure answers the
corresponding `ERR`, discards the model, and returns to `IDLE`. A partially
loaded or unverified model is never runnable.

### Operation

`RUN` is answered immediately by `ACK` and the state becomes `RUNNING`. An
accepted `RUN` that is **not** abandoned by an accepted `ABORT` or `RESET` then
has exactly one **terminal response**, sent when the operation ends, carrying
the `SEQ` of that `RUN`. An abandoned one has none — the two abandonment rows
below are exactly the cases where the count is one reply, not two:

| Ending | Terminal response | State afterwards |
| --- | --- | --- |
| the operation completed | `RESULT` | `READY` |
| the arithmetic contract was violated | `ERR_INTERNAL`, `detail` carries the subcode | `FAULT` |
| `ABORT` was accepted first | none; the transaction is abandoned | `READY` |
| `RESET` was accepted first | none; the transaction is abandoned | `IDLE` |

`ERR_INTERNAL` is a terminal response, not an unsolicited frame: it answers the
`RUN` and echoes its `SEQ`, so section 2's rule that every device frame answers
a host command still holds. A host waiting on a `RESULT` must accept
`ERR_INTERNAL` as ending the same wait.

Both terminal responses go into the replay slot, so either survives being lost
on the wire.

`STATUS` during `RUNNING` returns `STATUS_REP` carrying the current token
index, so a host can show progress across an interval of seconds.

`ABORT` during `RUNNING`, carrying a target that matches the active `run_id`,
is answered by `ACK`, returns the state to `READY`, sets the slot outcome to
`ABORTED`, and produces no terminal response for the abandoned operation. If the
operation completes before the `ABORT` is processed, the device is already
`READY`, the terminal response has already been sent, and the `ABORT` answers
`ERR_RUN_ENDED`.

A host must accept either outcome of that race, and the reply alone tells them
apart: `ACK` means the abort won, `ERR_RUN_ENDED` means the operation won and
its terminal response is stored. In the second case the host retransmits the
`RUN` to replay that response. Neither outcome leaves work running that the host
does not know about, and neither requires the host to *start* an operation in
order to discover which happened.

## 9. Errors

| Code | Name | Cause |
| --- | --- | --- |
| `0x01` | `ERR_VERSION` | protocol major version mismatch |
| `0x02` | `ERR_BAD_TYPE` | unknown `TYPE` |
| `0x03` | `ERR_BAD_LENGTH` | `LEN` wrong for a known `TYPE` |
| `0x04` | `ERR_BAD_STATE` | command not legal in the current state |
| `0x05` | `ERR_BAD_OFFSET` | chunk offset is not the expected next offset |
| `0x06` | `ERR_IMAGE_LENGTH` | chunk overruns the declared length, or `MODEL_END` arrived short |
| `0x07` | `ERR_IMAGE_HASH` | computed digest does not match the host-declared digest |
| `0x08` | `ERR_FINGERPRINT` | the image's fingerprint field is not the device's expected model |
| `0x09` | `ERR_BAD_OP` | operation code outside `0x20` to `0x24`, which includes every raw model token ID |
| `0x0A` | `ERR_BAD_WIDTH` | width outside 1 to 64 |
| `0x0B` | `ERR_OPERAND_RANGE` | operand has a nonzero bit at or above `width` |
| `0x0C` | `ERR_NO_RUN` | `ABORT` whose target matches no transaction the device holds |
| `0x0D` | `ERR_INTERNAL` | arithmetic contract violated; `detail` carries a subcode |
| `0x0E` | `ERR_IMAGE_IDENTITY` | length or computed digest does not match the **device-pinned** canonical image |
| `0x0F` | `ERR_RUN_ENDED` | `ABORT` whose target names a transaction that already produced its terminal response |
| `0x10` | `ERR_RUN_ID_REUSE` | `RUN` repeating the key's `run_id` with different `op`, `width`, `a`, or `b` |
| `0x11` | `ERR_NOT_NEGOTIATED` | a command requiring a completed `HELLO` arrived before one |
| `0x12` | `ERR_BAD_RUN_ID` | `RUN` or `ABORT` naming `run_id` zero, which is reserved for "no transaction" |

### Validation precedence

More than one error can apply to a single frame, and the codes have different
state transitions, so the order is fixed rather than left to the implementation.
A device stops at the first failure and answers only that code:

1. frame well-formedness, from section 10 — discarded, never answered;
2. `ERR_BAD_TYPE`;
3. `ERR_BAD_LENGTH`;
4. `ERR_VERSION`, then `ERR_NOT_NEGOTIATED`;
5. `ERR_BAD_RUN_ID`, for the two commands that name a transaction, then
   transaction identity for those same two: the replay and `ERR_RUN_ID_REUSE`
   checks of section 8 for `RUN`, and the target table for `ABORT`. The zero
   check comes first within this step because zero is the empty key's own value,
   so a zero `run_id` reaching the matcher would compare equal to a slot that
   holds no transaction;
6. `ERR_BAD_STATE`, including `BUSY`, which is the `RUNNING` case of it;
7. payload validation, in field order: `ERR_BAD_OP`, `ERR_BAD_WIDTH`,
   `ERR_OPERAND_RANGE` for `RUN`; `ERR_IMAGE_IDENTITY` for `MODEL_BEGIN`, whose
   declared length must equal the device-pinned image length exactly;
   `ERR_BAD_OFFSET` then `ERR_IMAGE_LENGTH` for `MODEL_CHUNK`; the numbered
   `MODEL_END` sequence above;
8. execution errors, which is `ERR_INTERNAL` alone.

The ordering is not arbitrary. Cheap checks precede expensive ones, checks on
the frame precede checks on the device, and identity precedes payload validation
so that a replayed `RUN` gets its stored answer rather than being re-validated
against state that may have changed. Three consequences are worth naming: a
`RUN` with a bad width sent during `RUNNING` answers `BUSY`, not
`ERR_BAD_WIDTH`, because state precedes payload; a `MODEL_BEGIN` with a wrong
declared length answers `BUSY` in `RUNNING` and `ERR_BAD_STATE` in `FAULT` for
the same reason, so `ERR_IMAGE_IDENTITY` is reachable only from `IDLE`,
`LOADING`, and `READY`; and a repeated `RUN` whose stored outcome is
`ERR_INTERNAL` replays that error rather than reporting `ERR_BAD_STATE` for
`FAULT`, because identity precedes state for a command that names a transaction
the device holds.

Placing the `MODEL_BEGIN` length check at step 7 rather than leaving it
unstated is what makes the command single-valued. **Once negotiation has
succeeded and the state admits the command** — steps 4 and 6, both of which
precede step 7 — it has exactly two outcomes in each of the three states that
accept it: `ACK` and the state transition in the matrix, or
`ERR_IMAGE_IDENTITY` and no change whatever. Which one occurs is then decided
by one comparison against a device-pinned constant, not by any device state.
That qualification is not decoration: in `RUNNING` and `FAULT` the command
answers `BUSY` or `ERR_BAD_STATE` and the length is never compared, and while
the negotiation latch is clear it answers `ERR_NOT_NEGOTIATED` in every state.
An earlier version omitted it and read as though the length comparison always
ran. An implementation that reads only section 8's matrix, only the model-load
section, or only this list must arrive at the same behavior.

`ERR_INTERNAL` is how the device satisfies the rule in
`docs/ORACLE_SEMANTICS.md` that a zero divisor must be rejected explicitly
rather than certified as some arbitrary numeric value. The device enters
`FAULT` and never produces a `RESULT` for that operation. It is the terminal
response for the accepted `RUN` and echoes its `SEQ`, as section 8 defines; it
is not a separate asynchronous notification, and section 11 gives the host's
recovery path out of `FAULT`.

## 10. Malformed input

The receiver discards, with no reply, on:

- CRC mismatch;
- a frame truncated by an early `END`;
- `LEN` inconsistent with the bytes actually received before `END`;
- `LEN` above 250;
- an `ESC` followed by any byte other than `ESC_END` or `ESC_ESC`;
- more than 256 unescaped bytes before an `END`, discarding until the next
  `END`;
- an empty frame.

Replying to a corrupt frame would let line noise drive the device's
transmitter, and a corrupt frame's `TYPE` and `SEQ` cannot be trusted. Silence
plus a host timeout is the correct recovery.

Well-formed frames that are semantically wrong get an `ERR` from section 9.

Every testbench that instantiates the transport must inject every case in this
section and in section 9, and must fail on any extra, missing, or blank device
output.

## 11. Retry and reset

Every rule here is a consequence of the command-by-state matrix in section 8.
Where the two appear to disagree, section 8 governs.

### Link-level retransmission

- Bad CRC or malformed frame: the host retransmits after its timeout, up to
  three attempts, then declares the link failed.
- `ERR_BAD_OFFSET`: the host sends `STATUS`, reads `bytes received`, and
  resumes from there. No windowing, no negative acknowledgements.

### Which commands are safe to retransmit blindly

`HELLO`, `STATUS`, and `RESET` are answered in every state and may be
retransmitted freely. A repeated `HELLO` re-answers identically and re-sets the
negotiation latch to the same value, whether that value is set or clear, so
retransmitting one is safe even across a version mismatch. `STATUS` changes
nothing at all.

**`RESET` is safe to retransmit because it is idempotent, not because it
changes nothing.** `RESET` changes a great deal — it empties the replay slot,
discards the loaded model, returns the device to `IDLE`, destroys any
`ERR_INTERNAL` subcode, and, as section 13 states, **clears the negotiation
latch**. What makes blind retransmission safe is that applying it twice leaves
the device exactly where applying it once did. The distinction matters to a host
writing a retry loop: a duplicate `RESET` arriving late, after the host has
re-sent `HELLO` and moved on, is *not* harmless — it clears the latch the
`HELLO` just set, and every subsequent command answers `ERR_NOT_NEGOTIATED`
until the host sends `HELLO` again. An earlier version of this paragraph
grouped `RESET` with `STATUS` as changing "no state a duplicate could corrupt",
which is true of `STATUS` and false of `RESET`. A host must therefore not
pipeline a `RESET` retransmission behind later traffic; it retransmits `RESET`
only while still waiting for that `RESET`'s own `ACK`, and re-negotiates
afterward.

`MODEL_BEGIN`, `MODEL_CHUNK`, and `MODEL_END` are idempotent under the exact
repeat of the same frame:

- a repeated `MODEL_CHUNK` with the same `SEQ`, offset, and data re-`ACK`s and
  changes no state;
- a repeated `MODEL_BEGIN` in `LOADING` restarts the load from offset zero,
  which is what a host that lost the first `ACK` wants;
- a repeated `MODEL_END` in `READY` re-`ACK`s without re-verifying and without
  leaving `READY`.

**How a device recognizes a repeated chunk**, since "changes no state" is not
free. The digest is computed streaming as chunks arrive, and a SHA-256 that has
already absorbed a chunk cannot un-absorb it, so the replay must be detected
*before* either the digest or the image memory is touched:

1. compare `offset` against the expected next offset. Greater is
   `ERR_BAD_OFFSET`; equal is a new chunk and takes the normal path;
2. lower means the host is retransmitting. **Before reading anything**, test
   `offset + (LEN - 4) <= expected_next`. A chunk that fails this test straddles
   the boundary — it claims to repeat bytes the device has not received yet —
   and is answered `ERR_BAD_OFFSET` with no read performed;
3. only now read the `LEN - 4` bytes resident at that offset in image memory and
   compare them byte for byte with the payload. The count is `LEN - 4` for the
   reason given in section 8's model-load subsection: at `LEN - 5` a
   minimum-size chunk would compare **zero** bytes and every one-byte
   retransmission would be accepted as a match regardless of content;
4. equal: answer `ACK`, advance nothing, absorb nothing;
5. unequal: answer `ERR_BAD_OFFSET`. The host resynchronizes with `STATUS` as
   above.

**The bound test must precede the read, not accompany it.** An earlier version
of this list read the payload-length bytes first and rejected the straddling
case afterward, alongside the content mismatch. That ordering performs a read
the device has already been told may be out of range: a low `offset` with a
large `LEN` can address past the expected next offset and, at the top of the
image, past the allocation itself — which is the exact condition `ERR_INTERNAL`
subcode `0x0005` exists to report. Bounding first turns a potential
out-of-allocation read into an `ERR_BAD_OFFSET` the host can recover from, and
it costs one comparison. `expected_next` is the bound rather than the declared
image length because bytes at or above it are uninitialized: comparing against
them would match on whatever the memory happened to hold.

Step 2 is why no separate previous-chunk buffer appears in `MEMORY.md`: the
bytes are already in the image region, which is readable, so the comparison
costs a read port and a comparator rather than 246 bytes of storage. A device
that instead re-absorbed a repeated chunk would corrupt the digest of a
correctly transferred image, and the failure would surface at `MODEL_END` as an
`ERR_IMAGE_HASH` with no indication that the transfer itself was fine.

**Failed `MODEL_END` and fatal chunk errors are retry-stable.** Both discard the
model and return to `IDLE`, so the error reply is the only record that the
attempt happened. If that reply is lost, the host's retransmission arrives in
`IDLE`: a repeated `MODEL_END` answers `ERR_BAD_STATE` and a repeated
`MODEL_CHUNK` answers `ERR_BAD_STATE`, both without side effects. `ERR_BAD_STATE`
in `IDLE` after a load attempt therefore means "the load already failed and was
discarded", and the host restarts from `MODEL_BEGIN` rather than waiting for a
reply that will not come. The host must not read it as a fresh diagnosis of the
retransmitted frame.

Retransmitting any of the three during `RUNNING` answers `BUSY`, not `ERR`, so
a lost `ACK` during an operation costs a round trip and nothing else.

`RUN` joins this list under the replay rule of section 8, but its recovery is
worth stating separately because it is the only command whose duplicate could
otherwise start work.

### `RUN` retry

`RUN` produces an immediate `ACK` and then, unless the operation is abandoned by
an accepted `ABORT` or `RESET`, one terminal response seconds later — two
replies in the ordinary case and one when the host itself abandoned the work.
Safety comes from the replay rule in section 8, not from timing.

**Retransmit the `RUN` byte-for-byte, keeping its `run_id`.** A repeat is
idempotent in every state where the transaction still exists, so the host never
has to reason about which state the device reached:

| Device state when the repeat arrives | Reply | Operations started |
| --- | --- | --- |
| `RUNNING`, still the same operation | `ACK` | none |
| `READY`, operation completed | the stored `RESULT`, `REPLAYED` set | none |
| `FAULT`, operation faulted | the stored `ERR_INTERNAL`, with subcode | none |
| `READY`, the operation was aborted | `ACK` | none |
| `READY`, the `RUN` never arrived | `ACK`, operation begins | one, as intended |

Up to three attempts, then the link is declared failed.

Only the last row starts work, and only because the slot holds no such
transaction — the retransmission is the first copy to arrive, so running it is
exactly what the host asked for. Every other row is side-effect free. The
`REPLAYED` flag in row two is what keeps a recovered `RESULT` from being
mistaken for a fresh measurement.

Row four does **not** restart the aborted operation. A host that aborted an
operation and now wants it run issues a new `run_id`, which makes it a new
transaction and takes the last row. Restarting on a repeat would mean a
retransmitted `ABORT` and a retransmitted `RUN` could interleave into arbitrary
amounts of unrequested work, since each would undo the other.

**Why the earlier rule was wrong.** A previous version of this section said a
lost `ACK` could be recovered by retransmitting `RUN`, because a duplicate
during `RUNNING` would answer `BUSY`. That reasoning assumed the operation
always outlives the `ACK` timeout. A protocol invariant cannot depend on that:
an early internal fault, a future faster profile, or a changed clock can return
the device to a terminal state before the timeout. Without the replay slot the
same retransmission could then start a **second** operation.

The replay slot removes the race instead of assuming it away, which is why the
correction does not depend on those figures being accurate: it holds for any
operation duration. `STATUS` cannot close the hole either, since it reports only
the current state, and `READY` is ambiguous between "completed, response lost"
and "never received".

**`STATUS` is for progress, not for recovery.** During a long operation the host
may poll `STATUS` to read the token index and show progress. It is not part of
the retry path.

**Leaving `FAULT`.** Once the host has the `ERR_INTERNAL` and its subcode,
whether directly or by replay, the only exit is `RESET`, which returns the
device to `IDLE` and discards the model. The model must then be reloaded. A
host that sees state `FAULT` from a `STATUS` poll and has not seen the
`ERR_INTERNAL` should retransmit the `RUN` to replay it before resetting, since
`RESET` clears the subcode that says what failed.

`BUSY` is never an error. It carries the current token index and is the
device's statement that the command was understood and refused only because an
operation is in progress. A `RUN` carrying a *different* `run_id` gets `BUSY`
during `RUNNING`; a host should treat that as a bug in its own sequencing,
because it means it issued a new operation before the previous one ended, which
the stop-and-wait rule in section 8 forbids.

### Escape hatches

- `RESET` is accepted in every state, including `RUNNING` and `FAULT`. It
  aborts any operation without emitting a `RESULT`, discards the model, and
  returns to `IDLE`. It is the only way out of `FAULT`.
- `ABORT` starts an operation's abandonment only in `RUNNING`, where a target
  matching the active `run_id` answers `ACK` and returns to `READY` with the
  model intact and no terminal response. Elsewhere it is a query about a
  transaction the device may still remember, answered by the targeting table in
  section 8: `ACK` if that transaction was already aborted, `ERR_RUN_ENDED` if it
  already terminated, and `ERR_NO_RUN` if the device holds no such transaction.
  `ABORT` is therefore safe to retransmit byte for byte, and a stale duplicate
  can never abort an unrelated later operation, because its target `run_id` will
  not match the newer one.

## 12. Host timeouts

Two different quantities set these, and an earlier version of this section
sourced all of them to the wrong one.

| Wait | Timeout | Bound by |
| --- | --- | --- |
| Any reply except `MODEL_END` and `RUN`'s terminal response | 250 ms | transport |
| `MODEL_END` | 500 ms | transport plus digest finalization |
| `RUN`'s `ACK` | 250 ms | transport |
| `RUN`'s terminal response, `RESULT` or `ERR_INTERNAL` | `max(2000, 200 + 171 * width)` ms | twice the measured complete-operation count |

**Only the last row comes from the operation rather than the wire.** F2 proved
that the former 120 ms-per-token coefficient was too short: its memory-backed
divider takes 5,586 cycles for a wide divide and 7,602–8,066 for a Q16.48 divide
over the gate-pinned vectors (7,602 is the directed minimum), not the F0
placeholder of 128. Its replacement,
`max(2000, 500 + 1500 * (1 + 3 * width))` ms, was deliberately loose — 38.0 s at
width 8 and 290.0 s at width 64, more than twice `ARCHITECTURE.md`'s revised
literal projection — and was to stand only until a complete operation had been
measured. F6 measured it (`F6_PROTOCOL.md`), and the row above is that
measurement doubled.

The input is the gate-pinned worst case of a complete `RUN` at each width, in
device clock cycles, plus `handshake_k = 2`: the protocol layer's `cycles`
field exceeds the engine's own count for the same operation by exactly two
cycles, one at each end of the half-open interval defined above. At 50 MHz:

| width | measured cycles | at 50 MHz | ×2 | rounded up to 100 ms, floor 2,000 ms | `max(2000, 200 + 171 * width)` |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 8 | 33,558,330 | 0.6712 s | 1.3423 s | **2,000 ms** (the floor) | 2,000 ms |
| 16 | 67,775,012 | 1.3555 s | 2.7110 s | **2,800 ms** | 2,936 ms |
| 64 | 273,067,592 | 5.4614 s | 10.9227 s | **11,000 ms** | 11,144 ms |

The cycles per width unit are 4.19 M, 4.24 M and 4.27 M — linear to within
1.7% — so a linear rule is sound for the widths the gated transcript does not
exercise. 171 ms is twice the largest of those three (85.33 ms per width unit
at width 64); 200 ms is a transport allowance; the 2,000 ms floor is
unchanged. The formula is at or above both the doubled measurement and the
rounded row at all three measured widths, which is the condition for adopting
it beyond them. It was a simulation figure at the real divisor; F7 confirmed it
on the wire, 51.0% of the tightest budget unused (`F7_SILICON.md`).

The other three are transport-bound, and the longest such wait is the `ACK` for
a maximal `MODEL_CHUNK`. Its derivation, at the mandatory 115200:

- an unescaped frame is at most 256 bytes, and SLIP escaping doubles a payload
  made entirely of `0xC0` and `0xDB`, giving 512 bytes plus a trailing `END`.
  The image is opaque at this layer, so such a payload is legal, not
  hypothetical;
- 513 bytes at 10 bits per byte is **44.5 ms** outbound;
- the `ACK` is 6 unescaped bytes, at most 13 on the wire, **1.1 ms** back;
- the FT231X latency timer defaults to **16 ms** and can hold a short inbound
  reply for that long before the host sees it.

That totals **61.7 ms** before any device processing, so the previous 100 ms
gave 1.6x margin, not the "more than four times" this section used to claim.
250 ms restores **4.0x**. At 1 Mbaud the same wait is 21.3 ms, latency-timer
dominated, for 11.8x. A host that lowers the FT231X latency timer gains most of
the remainder, but the protocol must not require it.

`MODEL_END` is a 6-byte exchange, about 17 ms round trip, and the device work
behind it is finalizing a SHA-256 whose blocks were already consumed during
`LOADING`. 500 ms is far more than the arithmetic needs and is kept as a
deliberately loose bound on a once-per-load event.

`RUN` has two waits because it has two replies. The `ACK` figure is not
load-bearing for correctness: at small widths the operation can finish inside
it, and section 11 explains why the replay slot makes that harmless.

**A terminal response cancels the `ACK` timer.** If a `RESULT` or an
`ERR_INTERNAL` arrives for the outstanding `run_id` while the host is still
waiting for that `RUN`'s `ACK`, the host treats the `RUN` as accepted, stops the
`ACK` timer, and consumes the terminal response. It must not retransmit the
`RUN` on the strength of the missing `ACK`.

The device sends the `ACK` before it sends the terminal response, but the host
cannot rely on receiving both: a narrow operation can complete in tens of
milliseconds, and only the `ACK` need be lost for the two events to reach the
host out of the expected order. A terminal response is strictly stronger
evidence of acceptance than an `ACK` — it could not exist if the `RUN` had been
rejected — so treating it as proof is sound rather than merely convenient.
Without this rule the host would retransmit, get a `REPLAYED` copy of a result
it already holds, and be unable to tell that from a fresh one without inspecting
`flags`.

## 13. Version negotiation

This document is version **1.0**.

- `HELLO` and `HELLO_ACK` exchange major and minor versions.
- A major mismatch is fatal, and **`ERR_VERSION` is the answer to the mismatched
  `HELLO` itself**, not to the traffic that follows it. The host must not proceed.

  An earlier version of this document said the device answers `ERR_VERSION` to
  everything except `HELLO`, `STATUS`, and `RESET`, which contradicted the latch
  below: a mismatched `HELLO` *clears* the latch, and a clear latch answers
  `ERR_NOT_NEGOTIATED`. A device holding one bit cannot tell "never negotiated"
  from "negotiated and mismatched", so it cannot honor both rules. Rather than
  spend a second bit to distinguish two cases the host must treat identically —
  send a `HELLO` the device accepts — the mismatch is reported once, at the point
  it is detected. Everything after that is simply un-negotiated.

  This is a one-bit **latch**, not a sixth device state. It is orthogonal to
  section 6's state, which continues to advance and to be reported truthfully by
  `STATUS_REP`. Because `HELLO` is *answered* in every state — `HELLO_ACK` on a
  matching major, `ERR_VERSION` on a mismatching one — a host can always
  renegotiate by sending a `HELLO` the device accepts, and the lockout can never
  become permanent. `MEMORY.md` inventories the latch byte.

  `HELLO` is one of four commands whose response to a well-formed frame is not
  determined by device state alone, and which therefore occupy more than one row
  in section 8's state matrix. Any restatement of that matrix must keep every
  row; a collapsed row is how this document contradicted itself three times.
  The four split for two different reasons:

  - `HELLO` and `MODEL_BEGIN` each have **two** normative responses, decided by
    comparing one payload field against a device constant — the protocol major
    for `HELLO`, the declared image length for `MODEL_BEGIN`.
  - `RUN` and `ABORT` are decided partly against the reserved `run_id` value
    zero and, for `RUN`, against the replay slot's transaction key. Those
    comparisons sit at step 5 of section 9's precedence list, ahead of the state
    check at step 6, so the **zero-`run_id` rows** read identically across all
    five state columns, and the repeat-with-differing-fields row does wherever
    it is reachable. The remaining rows do not: a new `RUN`, a matching repeat,
    and a nonzero `ABORT` target all still depend on state or on the slot
    outcome. `RUN` takes four rows and `ABORT` two, and section 8 says which of
    the six are uniform.

  What is invariant across `HELLO`'s two rows is the device state: a `HELLO` of
  either kind leaves `IDLE`, `LOADING`, `READY`, `RUNNING`, and `FAULT` exactly
  as it found them, so version negotiation can never destroy a loaded image or
  interrupt a running operation. The parallel invariant for `MODEL_BEGIN` is
  stated in the model-load section: its rejecting row changes nothing at all.

  The latch records **negotiated**, not **mismatched**, and the difference is
  the whole point. It is set only by a `HELLO` whose major matches the device's,
  and it is cleared by a `HELLO` whose major differs, by `RESET`, and by power-on.
  While it is clear, every command except `HELLO`, `STATUS`, and `RESET` answers
  `ERR_NOT_NEGOTIATED`.

  Recording the mismatch instead, as an earlier version of this document did,
  left two ways past the check. A host that never sent `HELLO` at all was never
  latched and could load and run freely, so version negotiation was optional in
  practice. And because `RESET` cleared the latch, a host whose major had already
  been rejected could send `RESET` and proceed. Both disappear when the default
  is "not negotiated" rather than "no problem found": the check is now something
  the host must pass rather than something it must avoid failing.
- A minor difference is permitted. A higher minor may append optional trailing
  fields to `HELLO_ACK` and `STATUS_REP` only; a receiver ignores trailing
  bytes it does not understand in those two messages and nowhere else. Every
  other message has a `LEN` fixed by this version — exact for all but
  `MODEL_CHUNK`, whose `LEN` is any value from 5 to 250 because its payload is a
  4-byte offset plus 1 to 246 data bytes — and a `LEN` outside what this version
  fixes is `ERR_BAD_LENGTH`. An earlier version of this bullet said "an exact
  length", which is false for `MODEL_CHUNK` and would have made every chunk but
  one an error.
- There is no silent renegotiation and no feature probing by trial. A host
  that needs a capability checks the version and stops if it is absent.
