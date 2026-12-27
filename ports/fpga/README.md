# FPGA implementation

The inference implementation targets the Icepi Zero's Lattice LFE5U-25F
(ECP5) at 50 MHz. It executes the pinned learned transformer with a shared
fixed-math lane and a ternary add/subtract/skip matrix path. Model loading and
operations use the version 1.0 UART protocol.

The iCE40UP5K design is a separate memory/arithmetic sizing probe. Its fit is
not evidence that the complete inference engine fits an iCEBreaker. No iCE40
inference execution is claimed.

## Reference measurements

| Design | Place-and-route result | Verification scope |
| --- | --- | --- |
| UP5K memory/arithmetic probe | 2,816/5,280 LCs; 28/30 EBRs; 4/4 SPRAMs; 1/8 DSPs; 25.35 MHz against 12 MHz | 72 numeric vectors and 60 memory cases |
| ECP5 memory/arithmetic probe | 3,091/24,288 `TRELLIS_COMB`; 36/56 EBRs; 60.56 MHz against 50 MHz | 72 numeric vectors and 69 memory cases |
| ECP5 complete protocol/inference top | 14,823/24,288 `TRELLIS_COMB`; 6,343 FFs; 35/56 EBRs; 1/28 DSPs; 54.90 MHz against 50 MHz | 1,894 engine vectors; 125 transcript cases, 475 frames; 58 framing cases |
| One physical ECP5 board | Reference bitstream `f29f1cf2...`; model loaded in 112 chunks | 9/9 wire-drivable vectors; 122/125 transcript cases replayed |

These are reference measurements tied to particular sources, tools and, for
silicon, a bitstream and host-tool identity. Regenerate the evidence for the
commit under test before quoting new results.
An iCE40 LC and an ECP5 `TRELLIS_COMB` are different resource units.

## Build and test

From the repository root, host-only checks need a C compiler and Python:

```sh
make image-check
make f7-selftest
```

FPGA builds need Yosys, nextpnr-ice40/ecp5, icepack, ecppack, Verilator and a
C++17 compiler. [EVIDENCE.md](EVIDENCE.md) distinguishes exact-tool results
from flow reproduction on a different toolchain. On the pinned tools, after
committing the sources:

```sh
make f2-gate f2-gate-ecp5 f6-gate
make f2-tamper f2-tamper-ecp5 f6-tamper
```

To run the producers on another compatible toolchain:

```sh
BITGPT_ALLOW_UNPINNED_TOOLS=1 make f2-build f2-build-ecp5 f6-build
```

Unpinned runs still assert design semantics and safety thresholds, but report
tool-dependent resource, timing and bitstream values with `tools=unpinned`.
The assertion-only checks and tamper tests reject that evidence. A producer's
`BUILD=PASS` line is not an exact-tool gate pass.

Hardware access is explicit. `make f7-silicon ICEPI_PORT=<serial-port>` loads
volatile SRAM and exercises the protocol on an identified Icepi Zero. It does
not write flash. Other `*-load` and `*-check` board targets also access hardware;
inspect `make help` before using them.

## Documentation

- [ARCHITECTURE.md](ARCHITECTURE.md) — arithmetic, call sites and cycle estimates.
- [MEMORY.md](MEMORY.md) — tensor sizes, lifetimes and physical memory mapping.
- [PROTOCOL.md](PROTOCOL.md) — normative wire format and state behavior.
- [IMAGE.md](IMAGE.md) — canonical packed format and identity checks.
- [BOARD.md](BOARD.md) — supported parts, constraints and capacity boundaries.
- [PORTING_GUIDE.md](PORTING_GUIDE.md) — implementation contracts and extensions.
- [EVIDENCE.md](EVIDENCE.md) — verification commands, tool policy and claim scope.
- [F2_FIT.md](F2_FIT.md) — memory/arithmetic sizing measurements.
- [F3_ENGINE.md](F3_ENGINE.md), [F4_MATVEC.md](F4_MATVEC.md),
  [F5_TOKEN.md](F5_TOKEN.md) — primitive, matrix and sequence conformance tests.
- [F6_PROTOCOL.md](F6_PROTOCOL.md) — complete device and protocol simulation.
- [F7_SILICON.md](F7_SILICON.md) — bounded physical-board observations.
- [PROVENANCE.md](PROVENANCE.md) — copied/forked modules and licenses.
- [Numeric semantics](../../docs/ORACLE_SEMANTICS.md) — the exact oracle contract.

The `F2`–`F7` identifiers remain in filenames and tool interfaces for stability;
the current `f6` simulation suite includes the earlier numeric tests.
Comments in `rtl/`, `sim/` and `tools/` cite `PROTOCOL.md` by line number
from earlier revisions, and some of those numbers have drifted; follow the
section titles instead. The documents keep their own development correction
notes, which begin “An earlier version of this … said”.

## Limits

The reference protocol runs took 33,553,066, 67,762,474 and 273,067,592 cycles
at widths 8, 16 and 64: approximately 0.67, 1.36 and 5.46 seconds at 50 MHz.
A conventional ALU is much faster. This is a learned-computation and
conformance experiment, not an arithmetic accelerator benchmark.

Only nine of the 1,894 vectors can be driven by the wire protocol; the other
1,885 remain simulation-only. No all-input RTL proof, reduced-precision
profile, flash boot or environmental qualification is established. Full UP5K
inference fit remains unestablished.
