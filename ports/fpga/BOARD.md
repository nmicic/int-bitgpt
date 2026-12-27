# FPGA boards and capacity boundaries

## Full inference target: Icepi Zero

| Property | Value |
| --- | --- |
| FPGA | Lattice LFE5U-25F-6CABGA256, ECP5 |
| Clock | 50 MHz |
| USB bridge | FT231X, JTAG and UART |
| Constraints | [icepi-zero.lpf](constraints/icepi-zero.lpf) |
| Complete top | `rtl/bitgpt_protocol_icepi_top.sv` |
| UART | 115200 baud, 8N1; 434 clocks per bit |
| Configuration used in reference tests | Volatile SRAM; no flash writes |

Use the constraint file for pin assignments, not USB descriptors. Adapter
serial numbers are machine-specific. Without `ICEPI_PORT` the Makefile uses
the first serial adapter it finds. When more than one adapter is attached,
give `ICEPI_PORT` explicitly, for example
`make f7-silicon ICEPI_PORT=/dev/ttyUSB0` on Linux or
`ICEPI_PORT=/dev/cu.usbserial-XXXX` on macOS. These paths are placeholders.

The reference full-model bitstream SHA-256 is
`f29f1cf20d66ff6f9f52f695ccf9264c4934433dc41f096bf2beb3b97d3f2a23`.
The bounded physical test is documented in [F7_SILICON.md](F7_SILICON.md):
nine wire-drivable vectors and a protocol replay on one board. Earlier probe
configuration tests do not add inference coverage. The board results apply to the
recorded bitstream only.

## Sizing target: iCEBreaker

| Property | Value |
| --- | --- |
| Board | iCEBreaker v1.1a |
| FPGA | iCE40UP5K-SG48 |
| Clock | 12 MHz |
| Resources | 5,280 LCs, 30 EBRs (15,360 bytes), 4 SPRAMs (131,072 bytes), 8 DSPs |
| Constraints | [icebreaker-v1.1a.pcf](constraints/icebreaker-v1.1a.pcf) |
| Implemented sizing top | `rtl/bitgpt_f2_fit_top.sv` |

[F2_FIT.md](F2_FIT.md) reports a strict memory/arithmetic probe route, not a
complete inference implementation. The four SPRAMs are ganged for a 64-bit
port; low byte occupancy does not make individual primitives available.
Model/runtime byte totals alone do not establish fit. Full-model iCE40
execution is not demonstrated.

## Auxiliary comparison: Lattice iCEstick

The ICE40HX1K-STICK-EVN carries an iCE40HX1K, not a UP5K. Its 8,192-byte EBR
capacity is smaller than the 9,352-byte packed ternary weights alone. The
26,864-byte model payload plus 14,921-byte oracle inference runtime totals
41,785 bytes, about 5.1 times that EBR capacity, before transport overhead.

It is a possible target for isolated primitives or transport exercises, not
the full canonical model under this memory plan. HX1K measurements must not
be presented as UP5K fit evidence. See [MEMORY.md](MEMORY.md) for the separate
capacity and physical-placement calculations.

## Hardware safety and evidence

- Identify the board, part, package, oscillator and voltage/pin requirements
  before choosing a top or constraint file.
- Loading the wrong bitstream can drive unintended pins. A matching USB bridge
  does not identify the FPGA board.
- The supplied board-load targets use volatile configuration. Flash boot is
  outside the demonstrated profile.
- Simulation, successful configuration, wire-level parity and timing reports
  are different claims; record which one was actually tested.
- One board run establishes no yield, temperature, voltage or cross-board
  reliability result.
