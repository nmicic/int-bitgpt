# Memory and arithmetic sizing probes (F2)

## Scope

The iCE40UP5K probe instantiates the intended memory adapters, ternary
accumulator and serial Q16.48 lane. Its stimulus control keeps those resources
live for synthesis; it is not an inference scheduler. The ECP5 version replaces
SPRAM with a footprint-sized EBR adapter. Neither probe alone establishes
complete model fit or numeric correctness for all inputs.

## Reference routes

| Probe | Logic | Memory/DSP | Timing |
| --- | --- | --- | --- |
| UP5K memory/arithmetic | 2,816/5,280 LCs (53.3%) | 28/30 EBR, 4/4 SPRAM, 1/8 DSP | 25.35 MHz against 12 MHz |
| UP5K MODEL_END | 1,748/5,280 LCs | 1 EBR | 22.98 MHz against 12 MHz |
| ECP5 memory/arithmetic | 3,091/24,288 `TRELLIS_COMB`, 650 FF | 36/56 EBR, 1/28 DSP | 60.56 MHz against 50 MHz |
| ECP5 SHA-256 board test | 2,163 `TRELLIS_COMB` | 13/56 EBR, 0/28 DSP | 62.12 MHz against 50 MHz |
| ECP5 MODEL_END board test | 2,291 `TRELLIS_COMB` | 13/56 EBR, 0/28 DSP | 61.61 MHz against 50 MHz |

The UP5K leaves 2,464 LCs in the probe route, not a guaranteed scheduler
reserve. Adding 2,816 and 1,748 gives 4,564 LCs, but these are separate
netlists: their sum is not a combined fit. An exploratory drivable-control
variant measured 3,312 LCs; that number is not enforced by the supplied gate.
Full-model UP5K fit remains unestablished. ECP5 resource units are not iCE40 LCs.

To compare a fresh build with these measurements, run `make f2-gate` and
`make f2-gate-ecp5` in a clean checkout.

## Datapath and memory

The UP5K top retains four `SB_SPRAM256KA` blocks as a 16K×64 port, the
21-EBR arena organization of [MEMORY.md](MEMORY.md), and seven arithmetic
EBRs. One `SB_MAC16` serves the serial multiplier and nonlinear controller.
The lane supports full 64×64-to-128 multiplication, Q16.48 multiplication,
general signed division, safe exponential and inverse square root. It returns
eight little-endian 16-bit limbs with held request/response handshakes.

For general fixed-point division, consumers use limbs 0–3 for the oracle's
wrapped int64 result. Upper limbs represent the wide quotient, not an additional
oracle int64 guarantee. The directed `fp_div/narrowing_overflow` case checks
the full quotient and the narrowed oracle result separately.

The ternary accumulator rejects code `11` with sticky invalid status until a
new stream. Undefined lane opcodes 6 and 7 return eight zero limbs with
`rsp_internal_error`; the following legal request must still complete.

The memory-adapter tests cover byte masks, held responses, backpressure,
back-to-back requests, write-only behavior and uninitialized contents.
The UP5K suite has 50 SPRAM and 10 EBR cases. The ECP5 suite has 69 memory
cases, including bounds faults. Width, banking and port restrictions matter
even when nominal byte capacity is ample.

## Directed lane latencies

| Operation | Request-to-last-response cycles |
| --- | ---: |
| Q16.48 multiply, 1.5 × 2.0 | 140 |
| Full signed multiply, −7 × 9 | 130 |
| Q16.48 divide, 3.0 / 2.0 | 7,602 |
| Signed 128-bit divide, −100 / 32 | 5,586 |
| safe-exp(0) | 1,714 |
| safe-exp(−11) | 15 |
| inverse-sqrt(1.0) | 3,033 |
| Q16.48 divide by zero | 26 |
| Undefined opcode | 9 |

These are directed examples, not worst-case bounds. Across the 72 pinned
numeric vectors, safe-exp spans 15–3,884 cycles, fp_div 7,602–8,066 and
inverse-sqrt 3,033–3,163. Later whole-operation timing must be measured at the
engine or protocol interface, not extrapolated from one directed lane case.

## Model identity is a separate check

The arithmetic probe observes only an XOR of low bits of generated identity
constants. Synthesis can fold away the rest: that does not implement full
image authentication. The separate MODEL_END path contains the real length,
fingerprint and whole-image digest comparisons, and its six simulations cover
individual and combined failures, abort recovery and timing. The complete
protocol device uses that load path; see [F6_PROTOCOL.md](F6_PROTOCOL.md).

## Reproduction

```sh
make f2-gate
make f2-gate-ecp5
make f2-tamper
make f2-tamper-ecp5
```

These commands build and assert their corresponding probes, or test rejection
of forged evidence, on the pinned tools and a clean committed tree. The
assertion-only halves are `f2-check` and `f2-check-ecp5`. Numeric conformance
of the complete engine is tested by `make f6-gate`.
See [EVIDENCE.md](EVIDENCE.md) and [RTL provenance](PROVENANCE.md).
No physical iCE40 inference result follows from these routes.
