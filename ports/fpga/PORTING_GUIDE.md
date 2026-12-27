# FPGA porting guide

## Required behavior

The canonical profile executes the learned d32 ReLU transformer using the
Q16.48 behavior of [the oracle](../../include/bitgpt_model.h). Do not replace
the network with a hardwired AND/OR/XOR/ADD/SUB implementation. A conventional
ALU is the truth oracle, not the implementation being tested.

The model ID, source pins and image identity define separate contracts:

- [SPEC.md](../../SPEC.md) defines valid streams and task correctness.
- [Numeric semantics](../../docs/ORACLE_SEMANTICS.md) defines wrapping,
  division, normalization, quantization and per-element rounding.
- [IMAGE.md](IMAGE.md) and [image_identity.json](image_identity.json) define
  canonical bytes and their whole-image SHA-256.
- [PROTOCOL.md](PROTOCOL.md) defines framing, validation order, loading,
  state transitions, replay, reset, errors and timeouts.
- [MEMORY.md](MEMORY.md) defines buffers, lifetimes, banking and port needs.

A narrower arithmetic format is a new profile requiring its own oracle and
conformance evidence. Mutation tolerance or a finite battery does not establish
that a precision reduction preserves the canonical function.

## Implementation organization

The engine time-multiplexes one arithmetic lane across layers, heads, tokens
and output coordinates. Ternary matrix products use add/subtract/skip, while
scaling, attention, normalization and nonlinear functions still require wide
arithmetic. [ARCHITECTURE.md](ARCHITECTURE.md) maps operations to source calls.

Memory must use the intended block primitives with explicit width, addressing,
byte masks, arbitration and initialization. SPRAM powers up unknown. Load the
model through the specified image protocol; do not infer the large model as
distributed LUT ROM or assume retained contents after reset or power loss.

Reuse requires exact semantic comparison, not a similar module name. Record
source path, revision, SHA-256, license, changes and a regression for copied
modules. Existing records are in [PROVENANCE.md](PROVENANCE.md). No build
requires access to a sibling checkout.

## Conformance layers

| Layer | Required check | Existing reference |
| --- | --- | --- |
| Model image | Deterministic packing, independent round trip, malformed rejection and whole-image identity | [IMAGE.md](IMAGE.md) |
| Memory/arithmetic | Real adapters and lane, lint, structural tests, synthesis and strict routing | [F2_FIT.md](F2_FIT.md) |
| Numeric primitives | Bit equality against oracle-produced vectors, including faults and wrap boundaries | [F3_ENGINE.md](F3_ENGINE.md) |
| BitLinear | Quantization, ternary decoding, dot products, scale and actual tensor rows | [F4_MATVEC.md](F4_MATVEC.md) |
| Tokens and streams | Intermediate/state barriers, OP membership at t=5/6, ring wraps, carry/borrow and result feedback | [F5_TOKEN.md](F5_TOKEN.md) |
| Device protocol | Complete frames, load identity, state transitions, errors, retries, result/cycle fields | [F6_PROTOCOL.md](F6_PROTOCOL.md) |
| Physical board | Identified board, bitstream/model/tool hashes, wire transcript, outputs and cycle counts | [F7_SILICON.md](F7_SILICON.md) |

Vector producers must consume the pinned oracle rather than duplicate its
arithmetic. The `dump` frontend is not a complete acceptance producer: it does
not cover all widths or internal barriers. Testbenches must consume every
emitted vector and reject extra, missing or blank output.

Full-forward token parity compares the head after every token. An explicitly
named optimized profile may omit the side-effect-free head after OP, A and R
tokens, but must compare persistent state after every token and logits after
every B token used for a result decision. Do not silently weaken this boundary.

Fault and degenerate cases are part of the contract. In particular,
`fp_inv_sqrt(x <= 0)` returns zero and computation continues; this is not a
license to replace an oracle result with a device fault. Preserve the protocol's
advisory `LN_DEGENERATE` flag without changing the arithmetic.

## Extending and reproducing the port

Run the host oracle and image checks before changing RTL. Add directed oracle
vectors for the changed behavior and keep existing vectors. Measure resource
and timing consequences with actual synthesis and strict place-and-route;
neither source inspection nor byte totals prove fit.

The current cumulative engine suite uses `make f6-vectors`,
`make f6-engine-sim`, `make f6-frame-sim` and `make f6-protocol-sim`.
`make f6-protocol-sim-fast` uses a reduced serial divisor for development only.
The release check uses the board's real divisor.

After finalizing and committing the source, run the exact-tool gate and tamper
targets listed in [EVIDENCE.md](EVIDENCE.md). Producers record actual commands,
tools, inputs, outputs, hashes and statuses under `build/development/`;
assertion-only checks do not build or repair evidence. Never transfer a prior
commit's PASS line to a new commit without a new run.

Hardware testing needs the identified target and explicit serial-port selection.
`make f7-selftest` needs no board. `make f7-silicon ICEPI_PORT=<port>` performs
a volatile load and the wire tests. Do not add flash programming as an implicit
part of verification.

## Limits that must remain visible

The C induction certificate covers valid-stream task correctness for the pinned
model. The RTL tests cover a named finite vector set; they are not an all-input
RTL proof. Only protocol-accessible tests can be claimed on silicon. Physical
claims must identify configuration persistence, board count and environmental
scope. Reduced precision, another board and flash boot need separate evidence.
