# Complete protocol device and simulation (F6)

The device combines the inference engine, model loader, serialized SHA-256,
UART, SLIP, CRC-16, framing and state machine specified in
[PROTOCOL.md](PROTOCOL.md). The target is an Icepi Zero LFE5U-25F at 50 MHz.

## Reference results

| Check | Scope/result |
| --- | --- |
| Engine vectors | 1,894: lane 1,380; round 36; LayerNorm 118; quantizer 123; matvec 117; attention 79; token 32; run 9 |
| Fault/degenerate coverage | 25 fault vectors, 4 degenerate vectors, 390 traced tokens |
| Model pack cross-check | 1,169 ternary words against the 27,312-byte canonical image |
| Framing | 58 cases at the physical serial divisor |
| Device transcript | 125 cases, 475 frames; 63 errors, 9 discards, 6 runs, 1 replay, 2 aborts, 20 token checks |
| Device overhead | 2-cycle run handshake; chunk ACK latency 295–7,731 device cycles |
| Width 8 / 16 / 64 reference runs | 33,553,066 / 67,762,474 / 273,067,592 cycles |
| Routed resources | 14,823/24,288 `TRELLIS_COMB`; 6,343 FFs; 35/56 EBRs; 1/28 DSPs |
| Routed timing | 54.90 MHz at seed 1; 53.33 MHz at seed 2; 50 MHz constraint |

These are bounded reference results. Simulation uses `CLKS_PER_BIT=434`; a faster development simulation is
not a substitute for that wire-timing check. Same-seed builds are checked for
bitstream equality, separately from output parity.

## The transcript

`tools/fpga_vectors.c f6` writes `protocol_vectors.txt`, whose header is

```text
F6_PROTOCOL_VECTORS cases=125 frames=475 model=int-bitgpt-alu-d32-relu-s1337-v1 image_sha256=a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b image_bytes=27312 divisor=434 build_id=088b2d518138360c
```

The cases are grouped by what they interrogate:

| group | cases | what it fixes |
|---|---:|---|
| a framing | 9 | CRC mismatch, a frame truncated by an early `END`, `LEN` inconsistent with the frame, `LEN` above 250, an escape violation, an unescaped frame over 256 bytes, the empty frame, the empty frame as a flush, and the five-byte frame — all silence |
| b latching | 11 | every command before `HELLO`, the major-version mismatch, negotiation, and re-latching after an idle reset and after `RESET` |
| c type and length | 8 | three unknown type bytes and five commands whose `LEN` is wrong for their type |
| d state × command | 48 | the full matrix: 13 cases in `IDLE`, 12 in `LOADING`, 10 in `READY`, 13 in `RUNNING`, each command against each state |
| e the loader | 12 | minimum and maximum chunk lengths, an offset ahead of the writer, a wrapped offset, an exact repeat, a mismatched repeat, a straddle, `STATUS` mid-load, restart before and after a failed `MODEL_END`, the full image, and `MODEL_END` succeeding |
| f `RUN` arguments | 14 | seven rejected opcodes, three rejected widths, both operand ranges, and the two argument-order rules |
| g runs and replays | 5 | `add` at width 8, its replay, its reuse, `and` at width 16, `add` at width 64 |
| h abort | 7 | aborting an ended run, an unknown run, a running one, a repeat of an aborted one, a rerun of an aborted id, and a fresh run after an abort |
| i status and reset | 8 | `STATUS` after an abort and after a result, a repeated `STATUS` that must be equal, an untouched slot after a rejected `RUN`, `RESET` from `RUNNING`, and the unlatching that follows |
| j the cycles contract | 3 | the half-open interval, transport excluded, and a replay that is not a measurement |
| **total** | **125** | |

## The result lines

The three simulations the gate runs, verbatim from its logs:

```text
F6_FRAME=PASS cases=58 crc=194 discards=9 escapes=136 fails=0
```

```text
F6_PROTOCOL=PASS cases=125 frames=475 errors=63 discards=9 runs=6 replays=1 aborts=2 token_checks=20 fails=0 handshake_k=2 sim_cycles=568039086 chunk_ack_latency=295-7731 run_w8=33553066-33553066 run_w16=67762474-67762474 run_w64=273067592-273067592
```

```text
F6_PARITY=PASS vectors=1894 lane=1380 round=36 ln=118 quant=123 matvec=117 attn=79 token=32 run=9 faults=25 degenerate=4 trace_tokens=390 sim_cycles=605132260 attn_fault=5-5 attn_nk1=28445-28445 attn_nk2=62223-62287 attn_nk3=95249-95657 attn_nk4=128171-128411 attn_nk5=148574-148574 attn_nk6=186077-194871 attn_nk7=176509-228361 lane_fp_div=29-8581 lane_fp_mul=143-143 lane_inv_sqrt=18-3231 lane_op6=12-12 lane_op7=12-12 lane_safe_exp=18-3935 lane_wide_div=29-6565 lane_wide_mul=133-133 ln128=39009-39099 ln32=9015-12123 ln32_affine=13687-16795 matvec128x3=524-524 matvec128x32=5637-5733 matvec128x5=885-900 matvec32x12=893-893 matvec32x128=9477-9477 matvec32x17=1212-1212 matvec32x255=18110-18110 matvec32x32=2373-2469 matvec32x4=289-301 matvec32x6=431-467 matvec32x8=597-597 matvec32x96=7109-7109 matvec_fault=5-316 quant128=34604-35132 quant32=12388-21100 run_fault=1-10 run_n16=67762472-67775010 run_n64=273067590-273067590 run_n8=33553064-33558328 token=827479-1426355 token_fault=9-9
```

The parity line is byte-identical to F5's. 605,132,260 simulated cycles run in
82.4 s and 568,039,086 in 79.5 s, about 7.2–7.4 million simulated cycles per
second on an Apple M-series machine.

## The RTL

Eleven new modules, all under `ports/fpga/rtl/`. None of them holds a
datapath: every arithmetic result still comes from the F3–F5 engine.

| module | what it is | memory |
|---|---|---|
| `bitgpt_crc16.sv` | CRC-16/CCITT-FALSE, one byte per cycle: poly `0x1021`, init `0xFFFF`, no reflection, no final XOR, over `TYPE \| SEQ \| LEN \| PAYLOAD` before escaping | registers |
| `bitgpt_slip_rx.sv` | SLIP de-framing, RFC 1055 as `PROTOCOL.md` fixes it, one byte in and one unescaped byte out per pulse, no backpressure | registers |
| `bitgpt_slip_tx.sv` | SLIP escaping on the way out, expanding `0xC0` and `0xDB` as bytes go past and appending the trailing `END`; nothing buffered but the byte in flight, which is what keeps the TX buffer at 128 bytes | registers |
| `bitgpt_frame_rx.sv` | the receive half: de-framing, the CRC check and the staging memory behind one interface, so the core above sees whole validated frames and never a byte stream | 256 B block RAM |
| `bitgpt_frame_tx.sv` | the transmit half: the staging memory, the CRC generator and the escaper, so the core writes a payload and names a reply | 128 B block RAM |
| `bitgpt_model_loader.sv` | the load path between the RX payload memory and two consumers that must both see every image byte — the digest and `MODEL_END` path, and the footprint memory; `MODEL_BEGIN`'s 36-byte payload is forwarded verbatim | 448 B header window in the footprint |
| `bitgpt_run_ctrl.sv` | owns the sequencer's command port, the `cycles` counter and the abandonment reset; publishes the in-flight token index | registers |
| `bitgpt_protocol_core.sv` | the brain: version negotiation, the five device states, the eight-step validation precedence, the replay slot and the assembly of every device-to-host frame | registers |
| `bitgpt_protocol_device.sv` | the whole device: transport, core, load path and the F5 engine with its footprint memory, plus the identity constants, included from the generated headers with no literal fallback | — |
| `bitgpt_protocol_top.sv` | the synthesizable device: a clock, a reset, one serial pair and three status signals; no board specifics, so the simulation and the board see the same device | — |
| `bitgpt_protocol_icepi_top.sv` | the Icepi Zero top: the 50 MHz oscillator on ball M1 with no PLL, the serial pair (`usb_tx` K15 out, `usb_rx` K16 in), the power-on reset through the donor synchroniser, and five registered LEDs | — |

Two existing modules changed. `rtl/bitgpt_sequencer.sv` gained one output,
`output wire [31:0] run_token`, driven by `assign run_token = {24'd0,
tokens};` — the in-flight token counter the protocol needs and nothing else;
`rtl/bitgpt_engine_icepi_top.sv` and `sim/bitgpt_engine_sim_top.sv` were
updated for the new port. No other RTL file was touched, and
`rtl/bitgpt_ternary_accumulator.sv` and the LPF are untouched as always.

Reset domains: everything but the engine instance runs on `rst_n`. The engine
instance — `bitgpt_sequencer` and the footprint `bitgpt_ebr64` — runs on
`eng_rst_n`, which `bitgpt_run_ctrl` drops for exactly one cycle when a run is
abandoned. The footprint's storage array has no reset, so the loaded image
survives the pulse; only the request FSM and the engine's state are cleared.

LEDs on the board top, active-high: 0 heartbeat (bit 25 of a free-running
counter, 1.34 s at 50 MHz), 1 busy (`LOADING` or `RUNNING`), 2 ready (a model
is loaded and verified), 3 trouble (`FAULT`, or the last reply was an `ERR`),
4 a frame in flight. All five come from one register, so nothing in the LED
cone appears in a timing report; it costs five flops and one cycle of delay.

## Identity

The device is the authority on what it will accept, so the image length,
digest and fingerprint compiled into it are the constants the F2 gate
generates from the tracked `ports/fpga/image_identity.json` — the pin, not a
build output. Both generated headers are `include`d unconditionally: a device
built without them fails to elaborate rather than shipping a stale identity.

The build id is the first eight bytes of the SHA-256 over one line of ASCII
and its terminating newline (one LF), the same rule in the producer and in
the device:

```text
int-bitgpt-protocol/1.0 model=int-bitgpt-alu-d32-relu-s1337-v1 image_sha256=a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b image_bytes=27312 fingerprint=85a1925897161e9b clock_hz=50000000 baud=115200
```

which gives `build_id = 088b2d518138360c` only with the newline included. It
is this producer's stand-in for the synthesis manifest of `MEMORY.md`, which is
still not baked into the device: F7 ran on silicon with this build id
unchanged, and the part's `HELLO_ACK` reported exactly it (`F7_SILICON.md`).

`HELLO_ACK` is 64 bytes, big-endian, in this order:

| offset | bytes | field |
|---:|---:|---|
| 0 | 1 | protocol major |
| 1 | 1 | protocol minor |
| 2–9 | 8 | build id (`088b2d518138360c`) |
| 10–17 | 8 | model fingerprint (`85a1925897161e9b`) |
| 18–21 | 4 | image length (27,312) |
| 22–53 | 32 | image SHA-256 (`a0bca871…e21a0e2b`) |
| 54–55 | 2 | maximum chunk data |
| 56–59 | 4 | clock Hz (50,000,000) |
| 60–63 | 4 | baud (115,200) |

## What the three measured quantities mean

- **`cycles`.** The number of clock cycles in which `dev_state` read
  `RUNNING`, counted edge by edge as the half-open interval `[start, end)` —
  start the edge that commits the key and enters `RUNNING`, end the edge on
  which the terminal result becomes available. The testbench counts it
  independently of the device.
- **`handshake_k = 2`.** `cycles` minus the engine's own `cmd_cycles` latched
  at the engine's done edge. It is constant across every operation and smaller
  than one byte time, which is the evidence that the reply's serialization is
  not folded into the count. The three run spans are therefore the F5
  sequencer spans plus exactly two: 33,553,066 at width 8, 67,762,474 at 16
  and 273,067,592 for the 64-bit `add`.
- **`chunk_ack_latency = 295–7731`.** Cycles from the host's start of the stop
  bit of a command frame's last wire byte to the start bit of the reply's
  first wire byte, measured only over `MODEL_CHUNK` `ACK`s — the one command
  class whose reply is pure protocol turnaround with no engine work behind it.
  Any other reply would fold an operation's millions of cycles into the same
  number and say nothing about the transport.
- **The token index** is not read live into a reply. The writer serialises the
  reply a byte at a time, so a counter that advanced mid-reply would tear
  across the four bytes; the index is latched on the one edge that requests
  the reply and masked there to the two cases the protocol allows a non-zero
  value — captured state `RUNNING` and captured outcome `PENDING`. The
  testbench brackets every reported index between two samples of the device's
  raw counter, taken at the instant the host began the stop bit of the
  command's last wire byte and at the instant the reply's first start bit
  fell, and also requires it monotone within an operation and never above
  `1 + 3 × width`. `token_checks=20` counts those checks.

## Timing on the ECP5

| route | `TRELLIS_COMB` | `TRELLIS_FF` | `DP16KD` | `MULT18X18D` | Fmax | bitstream SHA-256 |
|---|---:|---:|---:|---:|---:|---|
| seed 1, netlist run 1 | 14,823/24,288 | 6,343 | 35/56 | 1/28 | 54.90 MHz | `f29f1cf20d66ff6f…b97d3f2a23` |
| seed 1, netlist run 2 | same | same | same | same | 54.90 MHz | identical to the above, byte for byte |
| seed 2, netlist run 2 | same | same | same | same | 53.33 MHz | `125abbf946c1faad…46a19596` |

Both seeds meet the 50 MHz constraint. Against the F5 exerciser's 12,297
`TRELLIS_COMB`, 5,384 `TRELLIS_FF` and 32 `DP16KD`, the protocol top adds
2,526 combinational cells, 959 flops and 3 block RAMs — the transport with its
two staging memories, the loader, the run controller and the protocol core —
and that is the price of replacing the F5 stand-in driver with the real one.
`synth_ecp5` reports 11,191 `LUT4`, 1,546 `CCU2C`, 1,187 `PFUMX`, 28
`L6MUX21`, 6,343 flip-flops, 35 `DP16KD` and 1 `MULT18X18D`; those are
synthesis cells and are never mixed with the packed counts above. Nothing here
is compared to the F2 probe's 3,091 `TRELLIS_COMB`, a different design, nor to
any iCE40 LC, and none of it is a fit claim for the port.

## Reproduction

```sh
make f6-vectors f6-protocol-vectors
make f6-engine-sim f6-frame-sim f6-protocol-sim
make f6-gate
make f6-tamper
```

The gate and tamper targets require a committed clean tree and the pinned
toolchain; see [EVIDENCE.md](EVIDENCE.md). The complete device was tested on
one physical board as described in [F7_SILICON.md](F7_SILICON.md). Simulation
of sub-unit vectors must not be relabeled as physical execution.
