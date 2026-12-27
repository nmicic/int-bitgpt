# Verification and evidence

## What the checks establish

The C oracle certificate, finite RTL comparisons, place-and-route reports and
physical-board tests have different scopes. A PASS from one is not a substitute
for another. The port's reference measurements are summarized in
[README.md](README.md). Each new revision needs its own build record.

## Content and source identity

- `ORACLE.sha256` pins five canonical C/model files. `make manifest` verifies
  them, and `make check-full` runs the battery and both verifier backends.
- `image_identity.json` pins the packed image and canonical streams.
  `make image-check` checks identity, round-trip bytes, malformed rejection and
  repeatable packing. The model fingerprint does not cover the 13 beta scales
  and is not a cryptographic whole-image identity.
- `tools/f2_gate.py` pins 71 FPGA inputs, plus direct donor and fork hashes.
  The gate code itself is bound through the tested Git revision. An input-pin
  update records new source identity; it does not prove the edited design.

The FPGA producers record actual command arguments, tool paths and hashes,
input/output hashes, exit statuses, source commit and tree state. Their outputs
are under `build/development/`. Assertion-only checks rederive reported values
from those artifacts and compare with the declared expectations. They do not
run synthesis, routing or simulation to repair missing evidence.

Records are commit- and environment-bound. Moving a checkout or changing a
commit can invalidate recorded paths or hashes. Generate new evidence locally;
do not edit a prior record to make it appear current.

## Reproduction commands

Host-only:

```sh
make check-full image-check params-check links-check f7-selftest
```

FPGA, from a committed clean tree on the pinned tools:

```sh
make f2-gate f2-gate-ecp5 f6-gate
make f2-tamper f2-tamper-ecp5 f6-tamper
```

| Build plus assertion | Producer alone | Assertion alone | Scope |
| --- | --- | --- | --- |
| `f2-gate` | `f2-build` | `f2-check` | UP5K memory/arithmetic and MODEL_END probes |
| `f2-gate-ecp5` | `f2-build-ecp5` | `f2-check-ecp5` | ECP5 probe and board test designs |
| `f6-gate` | `f6-build` | `f6-check` | Full engine, framing, protocol and ECP5 route |

The negative-evidence tests require a passing control and reject forged commit,
input, tool, routing and synthesis records. The UP5K arm adds a MODEL_END
forgery; the engine arm also forges parity, vectors, image, transcript, cycles,
protocol parity and frame parity: six, five and twelve attacks respectively.
They operate in generated scratch worktrees, not in the source checkout.

New commit-bound PASS lines must come from new runs on that commit. Historical
resource tables and the dated silicon observations remain reference material,
not evidence that a modified checkout has passed.

## Two tiers of reproduction

**Tier 1: compatible-tool flow reproduction.** Run the producers with:

```sh
BITGPT_ALLOW_UNPINNED_TOOLS=1 make f2-build f2-build-ecp5 f6-build
```

A waived version mismatch produces a warning, marks the evidence and adds
`tools=unpinned` to the build line. The opt-in does not waive design checks.

| Class | On every toolchain | On the pinned toolchain |
| --- | --- | --- |
| Oracle/design values | Assert input and image identities, expected vectors, parity, memory rules, protocol counts, latencies and cycles | Same |
| Tool-independent requirements | Assert device capacities, probe logic ceiling, intended clock constraints and successful timing; require repeatable same-seed builds | Same |
| Tool-dependent measurements | Report resource/packing counts, routed Fmax and bitstream digests | Compare to exact declared pins |

An unpinned producer can print `BUILD=PASS`; that means its scoped checks
passed, not that exact-tool metrics were reproduced. All three assertion-only
checks and all three tamper entry points reject the opt-in variable and any
record containing `tools_unpinned`, `unpinned_tools` or `unpinned_reported`.
The variable must be unset or zero for exact-tool checks.

**Tier 2: exact-tool verification.** The tool-version prefixes currently
declared in `tools/f2_gate.py` are:

| Tool | Required prefix |
| --- | --- |
| Yosys | `Yosys 0.68+post (git sha1 c12172fbae8af5e20f6fb52e3d4e92d56ed587b6` |
| nextpnr-ice40 | `"nextpnr-ice40" -- Next Generation Place and Route (Version )` |
| nextpnr-ecp5 | `"nextpnr-ecp5" -- Next Generation Place and Route (Version nextpnr-0.11.1)` |
| Verilator | `Verilator 5.050` |
| icepack | `Usage: icepack [options] [input-file [output-file]]` |
| ecppack | `Project Trellis ecppack Version 1.4` |

The empty nextpnr-ice40 version and icepack usage banner reflect those builds'
actual output. Matching a version prefix is not sufficient to reuse another
machine's evidence: the asserter also checks the recorded tool binary hashes
and paths. Rebuild locally. Do not silently loosen numerical acceptance to
make a different toolchain look like the pinned one.

On the reference machine, an Apple M-series Mac, these tools came from the
Homebrew formulae `yosys` 0.68, `nextpnr-ice40` 0.11.1_1, `icestorm` 1.1,
`prjtrellis` 1.4_9 and `verilator` 5.050; `nextpnr-ecp5` 0.11.1 was a
separately built binary that none of them installs. The gates also pin exact
bitstream digests: a different build of the same versions may not reproduce
them and then supports only tier 1. The six gates (`make help`) take about ten
minutes on an idle 8-core machine of that kind (9.5 minutes on 22 December
2026, about 7 of them in `f6-gate`), longer under load, and write about 0.2 GB
of build output.

## Silicon

`make f7-selftest` needs no board. `make f7-silicon ICEPI_PORT=<port>` detects,
loads volatile SRAM and exercises the physical device. Other board-specific
load/check targets also access hardware; see `make help` and [BOARD.md](BOARD.md).

[F7_SILICON.md](F7_SILICON.md) records the bounded reference test. Its result
fields have four classes: exact device/bitstream/count/cycle comparisons;
a positive timeout-margin threshold; the host's self-hash identity; and
unasserted HELLO/model-load wall times. A different wall time is not a parity
failure, and a host self-hash is not an independent certificate.

Only 9 of 1,894 engine vectors are wire-drivable. The other 1,885 remain
simulation-only. All 475 transcript frames are replayed, but three of the
125 cases have no wire frames and are not hardware tests. No flash boot,
second-board replication, all-input RTL equivalence or reduced-precision
correctness follows from this evidence.
