# Physical ECP5 reference test (F7)

## Scope and identity

One Icepi Zero carrying an LFE5U-25F, CABGA256, was tested at 50 MHz with
volatile SRAM configuration and the version 1.0 UART protocol. The reference
bitstream SHA-256 is
`f29f1cf20d66ff6f9f52f695ccf9264c4934433dc41f096bf2beb3b97d3f2a23`.
The model image is the 27,312-byte image pinned in
[image_identity.json](image_identity.json), SHA-256
`a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b`.
The host is [protocol_host.py](tools/protocol_host.py).

The following result comes from the 2026-09-07 board run. A later build
needs its own verification to reproduce these observations.

```text
F7_SILICON=PASS device=LFE5U-25 bitstream=f29f1cf2 tool=ae2dd1d1c299 hello_ms=1.63 chunks=112 load_s=2.757 vectors=9/9 skipped=1885 replay=122/125 frames=475/475 cycles_w8=33553066 cycles_w16=67762474 cycles_w64=273067592 timeout_margin_min=51.0%
```

## What was exercised

- Detection of `LFE5U-25`, IDCODE `0x41111043`, and configuration of the
  pinned bitstream. A configuration success alone is not inference parity.
- HELLO identity fields before and after RESET: version, build ID, model
  fingerprint, image length/digest, maximum chunk payload, clock and baud.
- Transfer of the complete model in 112 chunks, followed by READY status.
  STATUS reports the pinned digest after successful MODEL_END verification;
  it is not an independent later memory rehash.
- Nine protocol-accessible vectors: six valid operations across widths 8,
  16 and 64, and three invalid-shape requests with expected error codes.
- Replay of 122 of 125 transcript cases, covering all 475 frames.

## Vector and timing boundary

| Vector | Expected result or error | Device cycles in the reference tests |
| --- | --- | ---: |
| `run/op3_n8` | `0x00000000000000e1` | 33,553,066 |
| `run/op0_n16` | `0x0000000000003030` | 67,762,474 |
| `run/op1_n16` | `0x0000000000008103` | 67,775,012 |
| `run/op2_n16` | `0x000000000000a5a5` | 67,774,896 |
| `run/op4_n8` | `0x00000000000000ff` | 33,558,330 |
| `run/op3_n64` | `0x0000000000000000` | 273,067,592 |
| `run/n0_shape` | `ERR_BAD_WIDTH` | Not a completed operation |
| `run/n65_shape` | `ERR_BAD_WIDTH` | Not a completed operation |
| `run/tok17_shape` | `ERR_BAD_OP` | Not a completed operation |

The width-8 ADD, width-16 AND and width-64 ADD operands coincide with the
simulation transcript's pinned runs, so their three cycle counts are compared
exactly. The other three completed operations are checked against bounds,
not against a single pinned cycle count. Cycles in a replayed RESULT must not
be treated as a new performance measurement.

The remaining 1,885 engine vectors address lane, rounding, LayerNorm,
quantizer, matvec, attention or token interfaces that no wire message exposes.
They are simulation results, not silicon results.

The three transcript cases not replayed are `j/cycles_half_open`,
`j/cycles_transport_excluded` and `j/replayed_not_a_measurement`. They contain
no frames. All 475 actual frames were exercised. The host resets before replay
to restore the transcript's initial state and uses a 60 ms minimum silence
window to account for USB/driver latency; neither adjustment changes expected
wire bytes.

## Meaning of the result fields

| Class | Fields |
| --- | --- |
| Exact comparisons | Device identity, bitstream digest, chunk/vector/transcript/frame counts and the three named cycle counts |
| Threshold | `timeout_margin_min` must be positive; 51.0% is observed, not a fixed acceptance value |
| Identity only | `tool` is the host script's current self-hash prefix |
| Unasserted wall-clock measurements | `hello_ms`, `load_s` |

The host RUN budget is `max(2000, 200 + 171 * width)` milliseconds, as
specified in [PROTOCOL.md](PROTOCOL.md). Host wall time includes transport,
USB, driver and runtime delay. It is not the device's cycle count or the
simulation's `chunk_ack_latency` measurement.

## Rerun on 22 December 2026

An Icepi Zero reporting `LFE5U-25`, IDCODE `0x41111043`, was tested again
from a clean single-commit copy of the tree. `make f6-gate` rebuilt the
bitstream with the reference SHA-256 above. The board test then passed on
its first attempt, 130 checks with no failures, and printed:

```text
F7_SILICON=PASS device=LFE5U-25 bitstream=f29f1cf2 tool=ae2dd1d1c299 hello_ms=2.40 chunks=112 load_s=2.893 vectors=9/9 skipped=1885 replay=122/125 frames=475/475 cycles_w8=33553066 cycles_w16=67762474 cycles_w64=273067592 timeout_margin_min=51.0%
```

The bitstream digest, the host tool hash and every asserted field equal the
2026-09-07 record. Only the two unasserted wall-clock fields differ:
`hello_ms` was 2.40 against 1.63, and `load_s` was 2.893 against 2.757. The
records do not establish whether this was the board used in September.

The rerun's [detect log](evidence/f7-20261222/detect.log),
[board-test log](evidence/f7-20261222/f7-silicon.log) and
[wire transcript](evidence/f7-20261222/wire-silicon-20261222T021050.log) are
included. The serial port name is replaced by `usbserial-XXXX`; nothing else
is altered. The raw logs of the September run are not included.

## Reproduction

`make f7-selftest` exercises the host without a board. After producing and
checking the FPGA build on a committed tree, hardware testing is explicit:

```sh
make f7-silicon ICEPI_PORT=<serial-port>
```

Identify the board first and read [BOARD.md](BOARD.md). The target loads SRAM,
not flash. Do not keep the UART open while the shared bridge is configuring
the FPGA. Retain the actual detect, load and wire logs with the hashes of
the bitstream, model, host and tested source. The December rerun's logs in
[evidence/f7-20261222/](evidence/f7-20261222/) record the bitstream and
image digests and the host tool hash prefix.

## Not established

This is a finite test on one board, not an all-input RTL proof, a second-board
replication or an environmental qualification. It does not establish MCU or
iCE40 inference, flash boot, gate-level simulation, or a reduced-precision
profile. The configuration was volatile; persistence after power-off is not
claimed. The host oracle's induction certificate and this hardware test have
different scopes and must not be conflated.
