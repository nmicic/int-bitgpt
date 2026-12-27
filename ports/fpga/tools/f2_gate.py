#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Produce or assert the F2 UP5K memory/arithmetic fit evidence.

``build`` is the producer.  It writes only below build/development/f2 and
records commands, tools, inputs, outputs, simulation, synthesis, and three
strict place/route runs, then does the same for the MODEL_END arm: the packed
image, six simulations, block and full synthesis of the SHA-256/comparator/UART
fit probe and two strict routes of it.  ``check`` is deliberately assertion-only: it never
invokes an RTL tool, and it is not a reader of its own evidence.  Every input
hash, every command, every artifact and every published number is declared in
this file; the evidence must agree with the code and with the re-derived
artifacts, never the other way round.

``build-ecp5`` and ``check-ecp5`` are the same discipline for the ECP5 arm
(work item T5): the F2 probe with BITGPT_F2_MEMORY_EBR defined, so the
SPRAM gang becomes the footprint-sized bitgpt_ebr64, plus the two Icepi test
tops, simulated, synthesised with synth_ecp5 and routed strictly with
nextpnr-ecp5 on the Icepi Zero's LFE5U-25F at 50 MHz, below
build/development/f2-ecp5 with its own evidence file.  Its numbers are ECP5
cells and never compared to an iCE40 LC.

``build-f6`` and ``check-f6`` are the engine arm (F6_PROTOCOL.md, which
superseded the F5 arm of F5_TOKEN.md, the F4 arm of F4_MATVEC.md and the F3
arm of F3_ENGINE.md and re-runs every F3, F4 and F5 vector): the oracle vector
producer compiled against the pinned headers and run twice -- once for the
engine vectors and once for the host/device protocol transcript -- the
sequencer-wrapped inference engine (LayerNorm, quantizer, matvec, attention,
embedding, round/clamp and lane commands, whole tokens and whole run_op
streams) simulated against every vector with the packed image loaded through
the debug port, the release image packed inside the build and the producer's
weight packing checked word for word against it, the protocol device of
ports/fpga/PROTOCOL.md simulated over a bit-banged serial line at the pinned
divisor against every frame of that transcript, the transport layer alone
driven over the same wire by its own unit testbench, and the protocol Icepi
board top synthesised twice and routed three times on the same part and
constraint, below build/development/f6.  Both vector files' digests, the
parity counts, the protocol and frame counts, every command latency span, the
chunk-ACK latency span,
the cells, the packed counts, Fmax and the bitstreams are pinned in
EXPECTED_ENGINE.  The arm is cumulative: each engine phase raises
ENGINE_PHASE, and the previous phase's vectors stay in the file.

Development helpers: ``header`` writes only the identity include, ``pins``
prints the input-hash table for the current tree, and ``numbers``,
``numbers-ecp5`` and ``numbers-f6`` print every measured value from the
artifacts in an arm's build directory so a reviewed commit can move the pins
after an intentional RTL change.

All three producers stop on a tool whose version is not the pinned one.
Setting BITGPT_ALLOW_UNPINNED_TOOLS turns that into a warning for the
producers alone, so the flow can be run through on another toolchain.  A
producer that actually waived a mismatch then splits its pins the way tier 1
of ports/fpga/EVIDENCE.md does: everything the oracle and the design
determine, and every threshold that does not depend on the exact tool build,
is asserted exactly as always, while the numbers synthesis and place-and-route
determine -- cell and packed counts, Fmax and bitstream digests -- are
reported instead of asserted (PinPolicy, expect_tool).  The result line then
carries this run's own numbers and a trailing ``tools=unpinned``, and the
evidence records the live values under a ``tools_unpinned`` marker.  The
``check`` actions and f2_tamper.py refuse both the variable and any record
carrying that marker.
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import time
from datetime import datetime, timedelta, timezone
from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
F2_BUILD = ROOT / "build/development/f2"
ECP5_BUILD = ROOT / "build/development/f2-ecp5"
# The selected arm.  BUILD and EVIDENCE are module globals on purpose: every
# path helper reads them at call time, so select_arm() in main() retargets the
# whole producer and checker at the ECP5 directory for the *-ecp5 actions.
ARM = "f2"
BUILD = F2_BUILD
EVIDENCE = BUILD / "evidence.json"
IDENTITY_FILE = ROOT / "ports/fpga/image_identity.json"
SELF = "ports/fpga/tools/f2_gate.py"
PCF = "ports/fpga/constraints/icebreaker-v1.1a.pcf"
TESTBENCH = "ports/fpga/sim/f2_blocks_tb.cpp"
SIM_TOP = "bitgpt_f2_blocks_sim_top"
FIT_TOP = "bitgpt_f2_fit_top"
MODEL_END_TOP = "bitgpt_model_end_fit_top"
SCHEMA = "int-bitgpt-f2-evidence-v4"
ECP5_SCHEMA = "int-bitgpt-f2-ecp5-evidence-v1"
# The engine arm: the sequencer-wrapped inference engine's LayerNorm,
# quantizer, matvec, attention, embedding, round/clamp and direct-lane
# commands, whole tokens and whole run_op streams simulated against the vector
# file the producer writes from the pinned oracle header (the token and run
# vectors on the packed image), the producer's weight packing checked against
# the packed image, the protocol device of ports/fpga/PROTOCOL.md simulated
# against the producer's host/device transcript over a bit-banged serial line,
# and the protocol board top routed on the Icepi Zero.  ENGINE_PHASE names the
# phase whose document owns the numbers (6: F6_PROTOCOL.md); the producer's
# modes, both vector file headers, the testbench verdicts and the gate lines
# all carry the same F<n> tag.
ENGINE_PHASE = 6
ENGINE_TAG = f"F{ENGINE_PHASE}"
ENGINE_ARM = f"f{ENGINE_PHASE}"
ENGINE_BUILD = ROOT / f"build/development/{ENGINE_ARM}"
ENGINE_SCHEMA = f"int-bitgpt-{ENGINE_ARM}-evidence-v1"
ENGINE_TESTBENCH = "ports/fpga/sim/engine_tb.cpp"
ENGINE_SIM_TOP_SOURCE = "ports/fpga/sim/bitgpt_engine_sim_top.sv"
ENGINE_SIM_TOP = "bitgpt_engine_sim_top"
# The arm's routed top is the protocol board top; the engine's own Icepi fit
# top stays a pinned, linted input so the F5 wrapper cannot rot unnoticed.
ENGINE_TOP = "bitgpt_protocol_icepi_top"
ENGINE_LINT_TOP = "bitgpt_engine_icepi_top"
ENGINE_VECTORS_SOURCE = "ports/fpga/tools/fpga_vectors.c"
ENGINE_VECTORS = "engine_vectors.txt"
# The protocol device (PROTOCOL.md): its testbench, sim top and transcript,
# and the serial divisor PROTOCOL.md:28-30 pins for the Icepi Zero's 50 MHz
# clock at 115200 baud.
ENGINE_PROTOCOL_TESTBENCH = "ports/fpga/sim/protocol_tb.cpp"
ENGINE_PROTOCOL_SIM_TOP_SOURCE = "ports/fpga/sim/bitgpt_protocol_sim_top.sv"
ENGINE_PROTOCOL_SIM_TOP = "bitgpt_protocol_sim_top"
ENGINE_PROTOCOL_VECTORS = "protocol_vectors.txt"
ENGINE_PROTOCOL_CLKS_PER_BIT = 434
# The transport layer's own unit testbench: the CRC, both SLIP codecs and the
# frame receiver and transmitter alone, driven through the real UARTs over two
# bit-banged serial lines at the same divisor.  Both files are gated inputs, so
# the cases they run are evidence and neither can move unnoticed.
ENGINE_FRAME_TESTBENCH = "ports/fpga/sim/frame_tb.cpp"
ENGINE_FRAME_SIM_TOP_SOURCE = "ports/fpga/sim/bitgpt_frame_sim_top.sv"
ENGINE_FRAME_SIM_TOP = "bitgpt_frame_sim_top"
# The device's build id (PROTOCOL.md HELLO): the first eight bytes of the
# SHA-256 over the one-line ASCII manifest, with its trailing newline,
#   int-bitgpt-protocol/1.0 model=<model_id> image_sha256=<hex>
#   image_bytes=<n> fingerprint=<hex> clock_hz=50000000 baud=115200
# built from ports/fpga/image_identity.json, the tracked pin.  Neither the
# header this file generates nor the RTL may carry the literal.
EXPECTED_BUILD_ID = "088b2d518138360c"
PROTOCOL_CLOCK_HZ = 50_000_000
PROTOCOL_BAUD = 115200
# The producer's weight-packing check must report exactly the image's ternary
# payload: five tensors, 1169 little-endian 64-bit words (IMAGE.md).
ENGINE_TERNARY_WORDS = 1169

DONOR_COMMIT = "24a983d8fe3c3e14a053ccc8456616711bc7e44c"
DIRECT_DONOR_HASHES = {
    "ports/fpga/rtl/donor/limb_mul16.sv":
        "72efc41634e1e23e2491d79c19d7e8cba0259a1c09457a97504c7c3d562dd8e7",
    "ports/fpga/rtl/donor/limb_scratch_ram.sv":
        "4c080d5cbabc6b7ee472fe171f7f42f36c238b6cba2f5e89c5d55904323b887d",
    "ports/fpga/rtl/donor/reciprocal_divider.sv":
        "f2ec1efac1a571a0dc50ba35909a7225e47f8f4753f0d537a9b2a9d3b463d6a5",
    "ports/fpga/rtl/donor/wide_register_file.sv":
        "4792a6fc58cbaffad2342b32673203904e11ca8fb846552053eba3f1edf29a60",
    "ports/fpga/rtl/donor/reset_synchronizer.sv":
        "4da89d6a4b0fac4caf698ef8813b1dd8c2302459eead1a1fea6baa43d2d9ecd3",
    PCF:
        "7e2dec405c6180c55673ef6dcccd202382241047ea3edece138a6baf864dc4e1",
}
FORK_HASHES = {
    "ports/fpga/rtl/bitgpt_wide_mul_serial.sv":
        "d049441531702a722d09a0c1cf0ffc5ca9dfcb59bf061a7c8e24bb7fcee2c510",
    "ports/fpga/rtl/bitgpt_nonlinear_controller.sv":
        "70e78b5be9e8d45265a4711fa57c3783a880c9923c9269e27aa40f0061af2fa6",
}

DONOR = {
    "mul": "ports/fpga/rtl/donor/limb_mul16.sv",
    "scratch": "ports/fpga/rtl/donor/limb_scratch_ram.sv",
    "reciprocal": "ports/fpga/rtl/donor/reciprocal_divider.sv",
    "register_file": "ports/fpga/rtl/donor/wide_register_file.sv",
    "reset": "ports/fpga/rtl/donor/reset_synchronizer.sv",
}
CUSTOM = {
    "wide_mul": "ports/fpga/rtl/bitgpt_wide_mul_serial.sv",
    "signed_divider": "ports/fpga/rtl/bitgpt_signed_divider.sv",
    "nonlinear": "ports/fpga/rtl/bitgpt_nonlinear_controller.sv",
    "lane": "ports/fpga/rtl/bitgpt_fixed_math_lane.sv",
    "ternary": "ports/fpga/rtl/bitgpt_ternary_accumulator.sv",
    "spram": "ports/fpga/rtl/bitgpt_spram64.sv",
    "ebr": "ports/fpga/rtl/bitgpt_ebr_bank.sv",
    "top": "ports/fpga/rtl/bitgpt_f2_fit_top.sv",
    # T5: the EBR-backed sibling of the SPRAM adapter and the Icepi wrapper of
    # the fit top; ECP5 arm only, but pinned like every other input.
    "ebr64": "ports/fpga/rtl/bitgpt_ebr64.sv",
    "icepi_top": "ports/fpga/rtl/bitgpt_f2_icepi_top.sv",
}

LANE_SOURCES = [
    DONOR["mul"], DONOR["scratch"], DONOR["reciprocal"],
    DONOR["register_file"], CUSTOM["wide_mul"],
    CUSTOM["signed_divider"], CUSTOM["nonlinear"], CUSTOM["lane"],
]
FULL_SOURCES = LANE_SOURCES + [
    DONOR["reset"], CUSTOM["ternary"], CUSTOM["spram"], CUSTOM["ebr"],
    CUSTOM["top"],
]
# Linting the fit top and simulating the SPRAM adapter need a model of the
# hard SPRAM primitive that yosys substitutes during synthesis. It is a
# lint/simulation source only and never appears in FULL_SOURCES.
SPRAM_MODEL = "ports/fpga/sim/ice40_spram_model.sv"
SIM_SOURCES = LANE_SOURCES + [
    CUSTOM["ternary"], CUSTOM["spram"], CUSTOM["ebr"], SPRAM_MODEL,
    "ports/fpga/sim/bitgpt_f2_blocks_sim_top.sv",
]
LINT_SOURCES = FULL_SOURCES + [SPRAM_MODEL]
# The ECP5 arm's probe: the fit top under BITGPT_F2_MEMORY_EBR instantiates
# bitgpt_ebr64 instead of the SPRAM gang, so neither the SPRAM adapter nor its
# model is read; the Icepi wrapper is the top.  Its simulation is the same
# blocks testbench against the same sim top under the same define.
ECP5_DEFINE = "-DBITGPT_F2_MEMORY_EBR"
ECP5_TOP = "bitgpt_f2_icepi_top"
ECP5_PROBE_SOURCES = LANE_SOURCES + [
    DONOR["reset"], CUSTOM["ternary"], CUSTOM["ebr"], CUSTOM["ebr64"],
    CUSTOM["top"], CUSTOM["icepi_top"],
]
ECP5_SIM_SOURCES = LANE_SOURCES + [
    CUSTOM["ternary"], CUSTOM["ebr"], CUSTOM["ebr64"],
    "ports/fpga/sim/bitgpt_f2_blocks_sim_top.sv",
]
LPF = "ports/fpga/constraints/icepi-zero.lpf"

# The engine arm: the engine's units, the sim top the vector testbench
# drives, the Icepi fit top that wraps the engine and the footprint-sized
# bitgpt_ebr64 behind the exerciser, and the F6 protocol device -- transport
# (CRC-16, SLIP, framing over the MODEL_END UARTs), negotiation and state
# machine, model loader and run controller -- with its own sim top and Icepi
# board top.  The matvec unit instantiates the F2 ternary accumulator
# unchanged, and the loader reuses the MODEL_END SHA-256, comparator and path
# unchanged.  The protocol board top is synthesised twice (determinism) and
# routed three times like the F2 probe; the two seed-1 routes must pack
# byte-identical bitstreams.
ENGINE_UNITS = {
    "lane_port": "ports/fpga/rtl/bitgpt_lane_port.sv",
    "round": "ports/fpga/rtl/bitgpt_round_clamp.sv",
    "layernorm": "ports/fpga/rtl/bitgpt_layernorm_unit.sv",
    "quantizer": "ports/fpga/rtl/bitgpt_quantizer_unit.sv",
    "matvec": "ports/fpga/rtl/bitgpt_matvec_unit.sv",
    "attention": "ports/fpga/rtl/bitgpt_attention_unit.sv",
    "embed": "ports/fpga/rtl/bitgpt_embed_unit.sv",
    "engine": "ports/fpga/rtl/bitgpt_engine.sv",
    "sequencer": "ports/fpga/rtl/bitgpt_sequencer.sv",
    "top": "ports/fpga/rtl/bitgpt_engine_icepi_top.sv",
    "crc16": "ports/fpga/rtl/bitgpt_crc16.sv",
    "slip_rx": "ports/fpga/rtl/bitgpt_slip_rx.sv",
    "slip_tx": "ports/fpga/rtl/bitgpt_slip_tx.sv",
    "frame_rx": "ports/fpga/rtl/bitgpt_frame_rx.sv",
    "frame_tx": "ports/fpga/rtl/bitgpt_frame_tx.sv",
    "model_loader": "ports/fpga/rtl/bitgpt_model_loader.sv",
    "run_ctrl": "ports/fpga/rtl/bitgpt_run_ctrl.sv",
    "protocol_core": "ports/fpga/rtl/bitgpt_protocol_core.sv",
    "protocol_device": "ports/fpga/rtl/bitgpt_protocol_device.sv",
    "protocol_top": "ports/fpga/rtl/bitgpt_protocol_top.sv",
    "protocol_icepi_top": "ports/fpga/rtl/bitgpt_protocol_icepi_top.sv",
}
ENGINE_RTL_SOURCES = LANE_SOURCES + [
    CUSTOM["ternary"], CUSTOM["ebr"], CUSTOM["ebr64"],
    ENGINE_UNITS["lane_port"], ENGINE_UNITS["round"],
    ENGINE_UNITS["layernorm"], ENGINE_UNITS["quantizer"],
    ENGINE_UNITS["matvec"], ENGINE_UNITS["attention"], ENGINE_UNITS["embed"],
    ENGINE_UNITS["engine"], ENGINE_UNITS["sequencer"],
]
ENGINE_SIM_SOURCES = ENGINE_RTL_SOURCES + [ENGINE_SIM_TOP_SOURCE]
# The engine's own Icepi fit top is no longer the routed top; it stays a
# linted, pinned input.
ENGINE_LINT_TOP_SOURCES = ENGINE_RTL_SOURCES + [
    DONOR["reset"], ENGINE_UNITS["top"],
]
ENGINE_SYNTHESIS_RUNS = (1, 2)
ENGINE_ROUTE_CONFIGS = (
    ("seed1-a", 1, "engine-run1"),
    ("seed1-b", 1, "engine-run2"),
    ("seed2", 2, "engine-run2"),
)
ENGINE_ROUTE_LABELS = tuple(label for label, _, _ in ENGINE_ROUTE_CONFIGS)

BLOCKS = {
    "ternary": ("bitgpt_ternary_accumulator", [CUSTOM["ternary"]], False),
    "multiplier": (
        "bitgpt_wide_mul_serial",
        [DONOR["mul"], DONOR["scratch"], CUSTOM["wide_mul"]], True),
    "divider": (
        "bitgpt_signed_divider",
        [DONOR["scratch"], CUSTOM["signed_divider"]], False),
    "nonlinear_controller": (
        "bitgpt_nonlinear_controller",
        [DONOR["scratch"], DONOR["reciprocal"], DONOR["register_file"],
         CUSTOM["nonlinear"]], False),
    "fixed_math_lane": ("bitgpt_fixed_math_lane", LANE_SOURCES, True),
}

# The MODEL_END arm (T3).  A second, separately synthesised probe on the same
# PCF pins: UART receiver, SHA-256, the five-check comparator and two LEDs.
# Its sources, simulations, isolated block counts, full synthesis and strict
# routes are pinned exactly the way the F2 probe's are.  The two probes are
# two netlists; their LC sum is arithmetic, not a fit claim (F2_FIT.md).
MODEL_END = {
    "sha256": "ports/fpga/rtl/bitgpt_sha256_serial.sv",
    "sha256_init": "ports/fpga/rtl/bitgpt_sha256_mem_init.vh",
    "check": "ports/fpga/rtl/bitgpt_model_end_check.sv",
    "path": "ports/fpga/rtl/bitgpt_model_end_path.sv",
    "uart_rx": "ports/fpga/rtl/bitgpt_uart_rx.sv",
    "uart_tx": "ports/fpga/rtl/bitgpt_uart_tx.sv",
    "top": "ports/fpga/rtl/bitgpt_model_end_fit_top.sv",
    "sha256_icepi_top": "ports/fpga/rtl/bitgpt_sha256_icepi_top.sv",
    "model_end_icepi_top": "ports/fpga/rtl/bitgpt_model_end_icepi_top.sv",
}
MODEL_END_FIT_SOURCES = [
    DONOR["reset"], MODEL_END["sha256"], MODEL_END["check"], MODEL_END["path"],
    MODEL_END["uart_rx"], MODEL_END["uart_tx"], MODEL_END["top"],
]
# The SHA-256 test top instantiates the comparator too.  Verilator resolved it
# through -Iports/fpga/rtl by file name, which hid its absence from this list
# until synth_ecp5 (which never searches) refused the netlist in T5.
SHA256_ICEPI_SOURCES = [
    DONOR["reset"], MODEL_END["sha256"], MODEL_END["check"], MODEL_END["uart_tx"],
    MODEL_END["sha256_icepi_top"],
]
MODEL_END_ICEPI_SOURCES = [
    DONOR["reset"], MODEL_END["sha256"], MODEL_END["check"], MODEL_END["path"],
    MODEL_END["uart_rx"], MODEL_END["uart_tx"], MODEL_END["model_end_icepi_top"],
]

# The F6 protocol device: the engine, the MODEL_END UARTs, SHA-256, comparator
# and path reused byte for byte, and the transport, loader, run controller and
# state machine on top of them.  The order is the one the development targets
# read (Makefile F6_PROTO_RTL_SOURCES), so the gate's netlist and the dev
# netlist are built from the same file list.
ENGINE_PROTOCOL_RTL_SOURCES = ENGINE_RTL_SOURCES + [
    MODEL_END["uart_rx"], MODEL_END["uart_tx"],
    ENGINE_UNITS["crc16"], ENGINE_UNITS["slip_rx"], ENGINE_UNITS["slip_tx"],
    ENGINE_UNITS["frame_rx"], ENGINE_UNITS["frame_tx"],
    MODEL_END["sha256"], MODEL_END["check"], MODEL_END["path"],
    ENGINE_UNITS["model_loader"], ENGINE_UNITS["run_ctrl"],
    ENGINE_UNITS["protocol_core"], ENGINE_UNITS["protocol_device"],
    ENGINE_UNITS["protocol_top"],
]
ENGINE_PROTOCOL_SIM_SOURCES = ENGINE_PROTOCOL_RTL_SOURCES + [
    ENGINE_PROTOCOL_SIM_TOP_SOURCE,
]
# The transport blocks on their own, in the order the development target reads
# them (Makefile F6_FRAME_SIM_SOURCES), so the gate's frame simulation and the
# development one are built from the same file list.
ENGINE_FRAME_SIM_SOURCES = [
    MODEL_END["uart_rx"], MODEL_END["uart_tx"],
    ENGINE_UNITS["crc16"], ENGINE_UNITS["slip_rx"], ENGINE_UNITS["slip_tx"],
    ENGINE_UNITS["frame_rx"], ENGINE_UNITS["frame_tx"],
    ENGINE_FRAME_SIM_TOP_SOURCE,
]
ENGINE_FIT_SOURCES = ENGINE_PROTOCOL_RTL_SOURCES + [
    DONOR["reset"], ENGINE_UNITS["protocol_icepi_top"],
]

UART_RX_SIM_TOP = "ports/fpga/sim/bitgpt_uart_rx_sim_top.sv"
# name -> (top, RTL sources, testbench, Verilator -G overrides, run arguments
# after the executable; IMAGE stands for the packed image).
IMAGE = "@image"
MODEL_END_SIMS = {
    "sha256": ("bitgpt_sha256_serial", [MODEL_END["sha256"]],
               "ports/fpga/sim/sha256_tb.cpp", [], [IMAGE]),
    "uart-rx": ("bitgpt_uart_rx_sim_top", [MODEL_END["uart_rx"], UART_RX_SIM_TOP],
                "ports/fpga/sim/uart_rx_tb.cpp", [], []),
    "model-end": ("bitgpt_model_end_path",
                  [MODEL_END["sha256"], MODEL_END["check"], MODEL_END["path"]],
                  "ports/fpga/sim/model_end_tb.cpp", [], [IMAGE]),
    # 1 Mbaud at 12 MHz and a 2^14-cycle idle timeout keep the fit probe's
    # fifteen host-side cases inside a minute of simulation.
    "model-end-fit": (MODEL_END_TOP, MODEL_END_FIT_SOURCES,
                      "ports/fpga/sim/model_end_fit_tb.cpp",
                      ["-GCLKS_PER_BIT=12", "-GIDLE_LOG2=14"], [IMAGE, "12", "14"]),
    # The Icepi Zero tops read their ROM from the gate's own copy of the image.
    "sha256-icepi": ("bitgpt_sha256_icepi_top", SHA256_ICEPI_SOURCES,
                     "ports/fpga/sim/sha256_icepi_tb.cpp",
                     ["-GREPEAT_LOG2=12", "-GHEARTBEAT_BIT=10"],
                     ["@image_sha256", "434", "3"]),
    "model-end-icepi": ("bitgpt_model_end_icepi_top", MODEL_END_ICEPI_SOURCES,
                        "ports/fpga/sim/model_end_icepi_tb.cpp",
                        ["-GHEARTBEAT_BIT=10", "-GIDLE_LOG2=16"], [IMAGE, "434"]),
}
# Pass line each simulation must print, and the fields pinned from it.
EXPECTED_MODEL_END_SIMS = {
    "sha256": ("SHA_TB=PASS", {"total": 288, "fails": 0, "host_words": 2304}),
    "uart-rx": ("UART_RX_TB=PASS",
                {"instances": 4, "bytes": 4404, "frame_errors": 8, "fails": 0}),
    "model-end": ("MODEL_END_TB=PASS",
                  {"cases": 15, "fails": 0, "worst_end_to_verdict": 7234}),
    "model-end-fit": ("MODEL_END_FIT_TB=PASS",
                      {"cases": 15, "fails": 0, "framing_errors": 0}),
    "sha256-icepi": ("ICEPI_TB=PASS",
                     {"lines": 3, "good": 3, "framing_errors": 0,
                      "led_pass": 1, "led_fail": 0}),
    "model-end-icepi": ("MODEL_END_ICEPI_TB=PASS",
                        {"cases": 7, "fails": 0, "framing_errors": 0}),
}
MODEL_END_BLOCKS = {
    "sha256_serial": ("bitgpt_sha256_serial", [MODEL_END["sha256"]]),
    "model_end_check": ("bitgpt_model_end_check", [MODEL_END["check"]]),
    "uart_rx": ("bitgpt_uart_rx", [MODEL_END["uart_rx"]]),
    "uart_tx": ("bitgpt_uart_tx", [MODEL_END["uart_tx"]]),
    "model_end_path": ("bitgpt_model_end_path",
                       [MODEL_END["sha256"], MODEL_END["check"], MODEL_END["path"]]),
}
MODEL_END_ROUTE_CONFIGS = (("seed1", 1, "model-end-run1"), ("seed2", 2, "model-end-run2"))
MODEL_END_ROUTE_LABELS = tuple(label for label, _, _ in MODEL_END_ROUTE_CONFIGS)
# ECP5 designs: label -> (top, sources, read_verilog defines); ROM_HEX stands
# for the packed image's hex the arm writes below its own build directory.
# The probe is synthesised twice (determinism, as on the iCE40), the two Icepi
# test tops once; the two seed-1 probe routes must pack byte-identical
# bitstreams.
ROM_HEX = "@rom_hex"
ECP5_DESIGNS = {
    "probe": (ECP5_TOP, ECP5_PROBE_SOURCES, (ECP5_DEFINE,)),
    "sha256-icepi": ("bitgpt_sha256_icepi_top", SHA256_ICEPI_SOURCES, (ROM_HEX,)),
    "model-end-icepi": ("bitgpt_model_end_icepi_top", MODEL_END_ICEPI_SOURCES,
                        (ROM_HEX,)),
}
ECP5_SYNTHESIS_RUNS = {"probe": (1, 2), "sha256-icepi": (1,), "model-end-icepi": (1,)}
ECP5_ROUTE_CONFIGS = (
    ("probe-seed1-a", 1, "probe-run1"),
    ("probe-seed1-b", 1, "probe-run2"),
    ("probe-seed2", 2, "probe-run2"),
    ("sha256-icepi-seed1", 1, "sha256-icepi-run1"),
    ("model-end-icepi-seed1", 1, "model-end-icepi-run1"),
)
ECP5_ROUTE_LABELS = tuple(label for label, _, _ in ECP5_ROUTE_CONFIGS)
# The packer and the oracle headers it compiles against; the image the
# simulations hash is produced inside the build, never taken from elsewhere.
PACK_MODEL_SOURCE = "ports/fpga/tools/pack_model.c"
PACK_MODEL_HEADERS = [
    "include/fp_math.h", "include/bitgpt_model.h", "include/model_int.h",
    "models/alu_d32_relu_s1337.h",
]
IMAGE_HEX_TOOL = "ports/fpga/tools/image_hex.py"

# Every build input except this file, pinned by content.  check() verifies
# these against the working tree before it believes anything the evidence
# says, so evidence whose recorded hashes were rewritten to match a changed
# input still fails; the change has to move this table in a reviewed commit,
# exactly as FORK_HASHES already required for the two donor forks.  This file
# cannot pin itself; it is bound by the clean-tree and HEAD checks instead.
# `f2_gate.py pins` prints the table for the current tree.
PINNED_INPUT_HASHES = {
    "include/bitgpt_model.h":
        "ef97449594f35da1d5678357d6f316d474fa5b84764f96decfde324b9fd0f29c",
    "include/fp_math.h":
        "38520b39b86f5fe90f7d92cd3a3026877e16370f15a85c9b5f22079e291abf6c",
    "include/model_int.h":
        "74b2835642ddda5fa41661f7ed26e008b42374b134cf8ebcd8ed4bee8851f4a3",
    "models/alu_d32_relu_s1337.h":
        "7688e3025c5de2bafe9173cabbb45256d5f71e75c5aa6d7b702747f25255f8da",
    "ports/fpga/constraints/icebreaker-v1.1a.pcf":
        "7e2dec405c6180c55673ef6dcccd202382241047ea3edece138a6baf864dc4e1",
    "ports/fpga/constraints/icepi-zero.lpf":
        "511c84c4cc881eca7fb223300880ffc022b05776bb1e51dc6beebbefb95624ef",
    "ports/fpga/image_identity.json":
        "b059d7c19839521b3ea03d1244f6e1c03b3de4a6110b8af81598c47649068e7c",
    "ports/fpga/rtl/bitgpt_attention_unit.sv":
        "ca6df56ca7bf02d15135910365195fe6f51d2f6866c0d2c7ab8683f9eddc9c71",
    "ports/fpga/rtl/bitgpt_crc16.sv":
        "d8c3c9456e529f35bdc192747e489d10f643b094e5f156689aa427a3219fc8ef",
    "ports/fpga/rtl/bitgpt_ebr64.sv":
        "98f477fdac04d88d7dfe918830a0a8eeb83f972cb161c8af68d127f42e35b12c",
    "ports/fpga/rtl/bitgpt_ebr_bank.sv":
        "d030b2b44085f2f5b77394bd596196682c653b891ba0b5df400009356df04676",
    "ports/fpga/rtl/bitgpt_embed_unit.sv":
        "bac10dfc968af72b7cdcfea0dc310262f593abda9cf9c13497d79ba503937593",
    "ports/fpga/rtl/bitgpt_engine.sv":
        "190bb86c1d45b1edc2f69826ea3d8cda777c257e41f8f55c42256d5e64032926",
    "ports/fpga/rtl/bitgpt_engine_icepi_top.sv":
        "7cce3743b722f7b6ee7cb9d5e7981fe4c106be01216e3f06732f97bbf93692d1",
    "ports/fpga/rtl/bitgpt_f2_fit_top.sv":
        "3402452fc8b4354c8f98b8c338ce84cb5c52dc9fc442b6ab1e94f48053180555",
    "ports/fpga/rtl/bitgpt_f2_icepi_top.sv":
        "7a0083dc337e1fe040d9fe0a56785ee117d1ce40e2d2d7b91f17a426a16c0eb5",
    "ports/fpga/rtl/bitgpt_fixed_math_lane.sv":
        "ff0b09f990100f0b4eaff730294ae9f024cf8c1e9d97158870da2cd021b8d122",
    "ports/fpga/rtl/bitgpt_frame_rx.sv":
        "4d366f4a4543f001d0a96b088cec452e9380a7ebb1b41dcbb004437590a6f78c",
    "ports/fpga/rtl/bitgpt_frame_tx.sv":
        "55c9985253f8a2b89f4626e34fcd4b4cb7396b5064d229290145696c0b4a51b7",
    "ports/fpga/rtl/bitgpt_lane_port.sv":
        "3ff532cb9629efb064ecba29077287634f15c55ead3599a7e4272028ff2ed2dd",
    "ports/fpga/rtl/bitgpt_layernorm_unit.sv":
        "90e265b5d324499b3c732ac7a986b37256a897f8eee848bb60b3666d9e283e6f",
    "ports/fpga/rtl/bitgpt_matvec_unit.sv":
        "23fed1b2c5fb935290e109e5aad70dfa5f98f18bab66975a3e257128960da990",
    "ports/fpga/rtl/bitgpt_model_end_check.sv":
        "deac6027c49b33f2107227b943b9b4ae756f29e1d56c27e603d99ed73e37a76d",
    "ports/fpga/rtl/bitgpt_model_end_fit_top.sv":
        "a3a2d1b08386f5416020c6b62b569fbb54a0377e55f5144c3085ff044277b94b",
    "ports/fpga/rtl/bitgpt_model_end_icepi_top.sv":
        "274d9a1e283971477caf47318d2ad1531f310aaa468b26c217fbb3aab8bad40f",
    "ports/fpga/rtl/bitgpt_model_end_path.sv":
        "043e44312886cb86748f2ccf810ab97109eee1443edfdc736d3ad19ee2d99551",
    "ports/fpga/rtl/bitgpt_model_loader.sv":
        "c78a98edb7ac3185f2cccc5d3463a78ad6b75b80a8417374ab2a07d961aa3edd",
    "ports/fpga/rtl/bitgpt_nonlinear_controller.sv":
        "70e78b5be9e8d45265a4711fa57c3783a880c9923c9269e27aa40f0061af2fa6",
    "ports/fpga/rtl/bitgpt_protocol_core.sv":
        "7f009278758404432480e5b333d09a294c4f2c260c6b7ae33e6089952f2cee4c",
    "ports/fpga/rtl/bitgpt_protocol_device.sv":
        "d5be01d95041eeaa576ed0a162b7c07e14fa9b0cd276d9f36b34dedffd062aa7",
    "ports/fpga/rtl/bitgpt_protocol_icepi_top.sv":
        "3cfd97424c46ec346a4f8a801b5c0ea51e67f0b29a3f5873cb248df6ed348ef4",
    "ports/fpga/rtl/bitgpt_protocol_top.sv":
        "88e251aff775a87f1d021d9498412b2c00e5bade0f69463bf25abccf85a8b110",
    "ports/fpga/rtl/bitgpt_quantizer_unit.sv":
        "bd9591da184b84277a36e1357bf8a2cf8e3e60dcfc0907e512cfa317a9917b8e",
    "ports/fpga/rtl/bitgpt_round_clamp.sv":
        "f6fe20a9d243b13b86cfe701d25e910c7504fbf875675d1a3e1ae7053dc7fb73",
    "ports/fpga/rtl/bitgpt_run_ctrl.sv":
        "81d3dc8d739164d94880cbbd983cb07d43a8e7830986f19347a928d5003b6862",
    "ports/fpga/rtl/bitgpt_sequencer.sv":
        "1d87e462e4f33375d35970ba39601ffea4bdc8e267886813c312004662a4f470",
    "ports/fpga/rtl/bitgpt_sha256_icepi_top.sv":
        "cefb34ce6885ad3a89227bf34686f67894800deaba6f628bf9844167169d7168",
    "ports/fpga/rtl/bitgpt_sha256_mem_init.vh":
        "15132f247d04ff07ba4e287dfb8946b536cca5716305b54683e338d3b0138cec",
    "ports/fpga/rtl/bitgpt_sha256_serial.sv":
        "6a96cc45a96184bfddbd0d8758df451eb2c455b51811c99e6c94e637bbe3d5ae",
    "ports/fpga/rtl/bitgpt_signed_divider.sv":
        "9cfe8908db369c4b0d8f054fcbd4553fdecc6d976ba02878720cc5fde4a6c9e4",
    "ports/fpga/rtl/bitgpt_slip_rx.sv":
        "d3ce29e2b38dc5a429c1d605f0c101080adaab415350a4fabb1a5b223421fcf8",
    "ports/fpga/rtl/bitgpt_slip_tx.sv":
        "4ea04c95d6972ed55ce315c471801aa086d01b28f3dd629c38935318035d927d",
    "ports/fpga/rtl/bitgpt_spram64.sv":
        "4a7604870f26b7cfd9c0706e23408d69e1d358c4260c58bd467182cc1845b142",
    "ports/fpga/rtl/bitgpt_ternary_accumulator.sv":
        "c137a7e889a3135a75529e3a501009dd444a57ba701ea659d10634c6cac9acfc",
    "ports/fpga/rtl/bitgpt_uart_rx.sv":
        "206e72a2a97493e92b1ddc35e46ad8e7bc3be908208968c1a87227f3dd891193",
    "ports/fpga/rtl/bitgpt_uart_tx.sv":
        "6cfa4c53d3edc5f59891fdf7265b2ba86f258597c0abb46859375071282341f7",
    "ports/fpga/rtl/bitgpt_wide_mul_serial.sv":
        "d049441531702a722d09a0c1cf0ffc5ca9dfcb59bf061a7c8e24bb7fcee2c510",
    "ports/fpga/rtl/donor/limb_mul16.sv":
        "72efc41634e1e23e2491d79c19d7e8cba0259a1c09457a97504c7c3d562dd8e7",
    "ports/fpga/rtl/donor/limb_scratch_ram.sv":
        "4c080d5cbabc6b7ee472fe171f7f42f36c238b6cba2f5e89c5d55904323b887d",
    "ports/fpga/rtl/donor/reciprocal_divider.sv":
        "f2ec1efac1a571a0dc50ba35909a7225e47f8f4753f0d537a9b2a9d3b463d6a5",
    "ports/fpga/rtl/donor/reset_synchronizer.sv":
        "4da89d6a4b0fac4caf698ef8813b1dd8c2302459eead1a1fea6baa43d2d9ecd3",
    "ports/fpga/rtl/donor/wide_register_file.sv":
        "4792a6fc58cbaffad2342b32673203904e11ca8fb846552053eba3f1edf29a60",
    "ports/fpga/sim/bitgpt_engine_sim_top.sv":
        "8a6e5f2a523740155c9bc7944bde7195dda332af1992c3e4b428ffb19e236ae0",
    "ports/fpga/sim/bitgpt_f2_blocks_sim_top.sv":
        "73adbad9634a4a36b9ba20bb0623727acc4ba5e81b6bfe66d8ae3e5436fc2018",
    "ports/fpga/sim/bitgpt_frame_sim_top.sv":
        "4c2cccec890bcc0dcb8207e913e823ea0431da8454e33e7317a851b997c26d60",
    "ports/fpga/sim/bitgpt_protocol_sim_top.sv":
        "3ef56ee9dd807e3160ea4aee1d53bc3ba5e19eaacc342c1dfc7625655741b77f",
    "ports/fpga/sim/bitgpt_uart_rx_sim_top.sv":
        "1ad4a7803a853f8def2df6bda98ff89e094c36f16077eb203ba03d9a467004d6",
    "ports/fpga/sim/engine_tb.cpp":
        "04308eb247758d16e582ef6cf3f23563fe5714d6568d8ef8efc1b5cb53475f7d",
    "ports/fpga/sim/f2_blocks_tb.cpp":
        "6cfdf759a44dc5c008cc234f5a3dddcd6ae4dd4d9ee1b69faf15831b67cf58c0",
    "ports/fpga/sim/frame_tb.cpp":
        "c347c648f5b8cc184c316b1eb5d22f7258b38c098a56ed94829d8fbe42ee08b0",
    "ports/fpga/sim/ice40_spram_model.sv":
        "6824d45b1010f894c9e0238f84ca23b30f67b6c752187b64006d13027e068e39",
    "ports/fpga/sim/model_end_fit_tb.cpp":
        "f08791c0533117dce4004ca9fa924fd3c1b9a60d85aece964efe42e781b7b2af",
    "ports/fpga/sim/model_end_icepi_tb.cpp":
        "3d7d0f8afb3665515690d9f6b386ff5d9e0d866d1832a4728763857901c9e02e",
    "ports/fpga/sim/model_end_tb.cpp":
        "11c5a80b06a4375bc57ec427292689a276b51fa0de91f44a492f370d076594e3",
    "ports/fpga/sim/protocol_tb.cpp":
        "a4501e9004a737904e7d05d7212c4c9b4d2a9bed115b11576f52809226e00aed",
    "ports/fpga/sim/sha256_icepi_tb.cpp":
        "3684a3e7e2342a6883c97891c53efb7b0b7b5d73759b58403c33ab0ae35a6df3",
    "ports/fpga/sim/sha256_tb.cpp":
        "32f117f31643f365fa26b1a8d1dfad96d94adc5ab931a79332426df87fd0fe20",
    "ports/fpga/sim/uart_rx_tb.cpp":
        "3659ec8f3bcb42c677a36411d0717706cea5e79f7dd1d3940d40ae297c4974a9",
    "ports/fpga/tools/fpga_vectors.c":
        "40e451f2b540de18c264287146b7a56e8cb7e5f3cca8c258f6078df15b1a3395",
    "ports/fpga/tools/image_hex.py":
        "8f2fb5b655d815d8e41684ac31e8470ec6572d6add3cf938b90077687ac90261",
    "ports/fpga/tools/pack_model.c":
        "a6e0022f7c04bd72d25032a056ea9a0775c55c3ff016897597e8ff7423534dcb",
}

EXPECTED_IDENTITY = {
    "image_bytes": 27312,
    "image_sha256":
        "a0bca87164128dfa8f4a541fcc07c8330e91a5ef3efdd57439b46191e21a0e2b",
    "fingerprint": "85a1925897161e9b",
}

# F0's rule is a *modelled, pre-place-and-route* profile-selection threshold:
# above roughly 60% of 5,280 the single-lane profile becomes the target and the
# four-wide multiplier is out of reach.  F2 is already the single-lane profile,
# so this is retained as a ceiling on the probe, not as a reserve claim.
MAX_FIT_LC = 3168
PART_LC = 5280
PART_EBR = 30
PART_SPRAM = 4
PART_DSP = 8

# Every number F2_FIT.md publishes.  The gate re-derives each one from the
# hash-verified artifacts and refuses to pass if any of them moves, so changing
# the RTL requires re-running the producer and moving these pins in a reviewed
# commit.  Publishing a measurement is not enforcing it; this is the enforcement.
EXPECTED_LC = 2816
EXPECTED_LUT4 = 2415
EXPECTED_FLIP_FLOPS = 612
EXPECTED_CARRY = 320
EXPECTED_EBR = 28                 # 21 mapped arenas + 7 arithmetic scratch
EXPECTED_ARENA_EBR = 21
EXPECTED_SPRAM = 4
EXPECTED_DSP = 1
EXPECTED_GLOBAL_BUFFERS = 5
EXPECTED_IO = 6
CONSTRAINT_MHZ = 12.0
PUBLISHED_FMAX_MHZ = {
    "seed1-a": 25.35,
    "seed1-b": 25.35,
    "seed2": 24.71,
}
EXPECTED_BITSTREAM_SHA256 = {
    "seed1-a":
        "c96e1aedc8bad06d8b7bca096fc06bbf3ba4bfd52580021f63642c6e3844d2d4",
    "seed1-b":
        "c96e1aedc8bad06d8b7bca096fc06bbf3ba4bfd52580021f63642c6e3844d2d4",
    "seed2":
        "b2fcee02a62784ad64c8b7bdff7cbfbca4479bf7813d715a3f55f11fa9277717",
}
# Isolated synth_ice40 counts per block.  Diagnostic and not additive, but
# pinned so a regression inside one block is reported as that block moving
# rather than only as the full probe's LUT4 drifting.
EXPECTED_BLOCK_RESOURCES = {
    "ternary": {"lut4": 170, "flip_flops": 67, "carry": 62,
                "ebr": 0, "spram": 0, "dsp": 0},
    "multiplier": {"lut4": 361, "flip_flops": 161, "carry": 69,
                   "ebr": 1, "spram": 0, "dsp": 1},
    "divider": {"lut4": 526, "flip_flops": 95, "carry": 67,
                "ebr": 1, "spram": 0, "dsp": 0},
    "nonlinear_controller": {"lut4": 849, "flip_flops": 185, "carry": 125,
                             "ebr": 5, "spram": 0, "dsp": 0},
    "fixed_math_lane": {"lut4": 1992, "flip_flops": 451, "carry": 257,
                        "ebr": 7, "spram": 0, "dsp": 1},
}
EXPECTED_LATENCIES = {
    "fp_mul": 140,
    "wide_mul": 130,
    "fp_div": 7602,
    "wide_div": 5586,
    "safe_exp_zero": 1714,
    "safe_exp_low": 15,
    "inv_sqrt_one": 3033,
    "divide_zero": 26,
    "illegal_op": 9,
}
# The oracle-derived vectors and the latency spread they actually measure.
# The directed cases above sample one point each; these are the ranges the
# cycle model in ARCHITECTURE.md has to budget against.
EXPECTED_PARITY = {
    "vectors": 72,
    "safe_exp_min": 15,
    "safe_exp_max": 3884,
    "inv_sqrt_min": 3033,
    "inv_sqrt_max": 3163,
    "fp_div_min": 7602,
    "fp_div_max": 8066,
}
# Memory-adapter cases the compiled smoke must have run: SPRAM write/read,
# every byte-mask bit, backpressure, back-to-back, and the EBR read enable.
# The SPRAM gang reports its full 16,384-word footprint and has no bound, so
# no bounds-fault case runs here; the ECP5 arm pins its own line.
EXPECTED_MEMORY = {
    "spram_cases": 50,
    "ebr_cases": 10,
    "words": 16384,
    "fault_cases": 0,
}
# The MODEL_END arm's numbers, pinned like the F2 probe's: isolated block
# counts (diagnostic, not additive), the full synthesis of the fit probe, both
# strict routes and their bitstreams.  `f2_gate.py numbers` prints the block.
EXPECTED_MODEL_END = {
    "synthesis": {
        "lut4": 1314,
        "flip_flops": 591,
        "carry": 192,
        "ebr": 1,
        "spram": 0,
        "dsp": 0
    },
    "blocks": {
        "sha256_serial": {
            "lut4": 902,
            "flip_flops": 314,
            "carry": 77,
            "ebr": 1,
            "spram": 0,
            "dsp": 0
        },
        "model_end_check": {
            "lut4": 173,
            "flip_flops": 7,
            "carry": 1,
            "ebr": 0,
            "spram": 0,
            "dsp": 0
        },
        "uart_rx": {
            "lut4": 52,
            "flip_flops": 39,
            "carry": 9,
            "ebr": 0,
            "spram": 0,
            "dsp": 0
        },
        "uart_tx": {
            "lut4": 35,
            "flip_flops": 23,
            "carry": 9,
            "ebr": 0,
            "spram": 0,
            "dsp": 0
        },
        "model_end_path": {
            "lut4": 1150,
            "flip_flops": 469,
            "carry": 144,
            "ebr": 1,
            "spram": 0,
            "dsp": 0
        }
    },
    "routes": {
        "seed1": {
            "lc": 1748,
            "ebr": 1,
            "spram": 0,
            "dsp": 0,
            "global_buffers": 4,
            "io": 6,
            "fmax_mhz": 22.98
        },
        "seed2": {
            "lc": 1748,
            "ebr": 1,
            "spram": 0,
            "dsp": 0,
            "global_buffers": 4,
            "io": 6,
            "fmax_mhz": 22.74
        }
    },
    "bitstream_sha256": {
        "seed1": "08a21191450a8d6c2554d941facbb9f69223e93f0f8e91ae7555c5edbd913e66",
        "seed2": "604189af3eceb76d2a46277703cd8f5f54b3e60ab3f5dac60e4de65575b95601"
    }
}

# The ECP5 arm's numbers.  TRELLIS_COMB and TRELLIS_FF are nextpnr-ecp5's
# packed counts; LUT4, CCU2C, PFUMX, L6MUX21, TRELLIS_FF, DP16KD and
# MULT18X18D are synth_ecp5 cells.  None is comparable to an iCE40 LC and none
# is a fit claim for the port: the probe is the F2 organisation on the other
# part, with the SPRAM gang replaced by 5,120 words of inferred block RAM.
# `f2_gate.py numbers-ecp5` prints the block from an arm build's artifacts.
ECP5_CONSTRAINT_MHZ = 50.0
ECP5_DEVICE = "LFE5U-25F-6CABGA256"
ECP5_PART = {"comb": 24288, "flip_flops": 24288, "ebr": 56, "dsp": 28}
EXPECTED_ECP5 = {
    "memory": {
        "spram_cases": 59,
        "ebr_cases": 10,
        "words": 5120,
        "fault_cases": 6
    },
    "synthesis": {
        "probe": {
            "lut4": 2597,
            "ccu2c": 196,
            "pfumx": 402,
            "l6mux21": 69,
            "flip_flops": 650,
            "ebr": 36,
            "dsp": 1
        },
        "sha256-icepi": {
            "lut4": 1807,
            "ccu2c": 139,
            "pfumx": 274,
            "l6mux21": 104,
            "flip_flops": 786,
            "ebr": 13,
            "dsp": 0
        },
        "model-end-icepi": {
            "lut4": 1903,
            "ccu2c": 149,
            "pfumx": 285,
            "l6mux21": 71,
            "flip_flops": 895,
            "ebr": 13,
            "dsp": 0
        }
    },
    "routes": {
        "probe-seed1-a": {
            "comb": 3091,
            "flip_flops": 650,
            "ebr": 36,
            "dsp": 1,
            "lutram": 0,
            "io": 8,
            "clock_buffers": 1,
            "fmax_mhz": 60.56
        },
        "probe-seed1-b": {
            "comb": 3091,
            "flip_flops": 650,
            "ebr": 36,
            "dsp": 1,
            "lutram": 0,
            "io": 8,
            "clock_buffers": 1,
            "fmax_mhz": 60.56
        },
        "probe-seed2": {
            "comb": 3091,
            "flip_flops": 650,
            "ebr": 36,
            "dsp": 1,
            "lutram": 0,
            "io": 8,
            "clock_buffers": 1,
            "fmax_mhz": 58.39
        },
        "sha256-icepi-seed1": {
            "comb": 2163,
            "flip_flops": 786,
            "ebr": 13,
            "dsp": 0,
            "lutram": 0,
            "io": 7,
            "clock_buffers": 1,
            "fmax_mhz": 62.12
        },
        "model-end-icepi-seed1": {
            "comb": 2291,
            "flip_flops": 895,
            "ebr": 13,
            "dsp": 0,
            "lutram": 0,
            "io": 8,
            "clock_buffers": 1,
            "fmax_mhz": 61.61
        }
    },
    "bitstream_sha256": {
        "probe-seed1-a": "eedfc08a0855d47d30628c8caf579ea0e139975d19d56f27b35f3d8830fe5b91",
        "probe-seed1-b": "eedfc08a0855d47d30628c8caf579ea0e139975d19d56f27b35f3d8830fe5b91",
        "probe-seed2": "6640ae6db16655666eb4c47e9a2d2677851ca3bc59ba7c868da20d5fc5d20a82",
        "sha256-icepi-seed1": "8e7432b532a49acf4c01d0716c9da3de0b6aacde74ae5a57eab595b1b03763fb",
        "model-end-icepi-seed1": "18b6c44d57527a56ad58be2ed34bc6036dc34988932493dbbef11e1f64706827"
    }
}

# Engine arm pins.  Both vector files are deterministic functions of the
# producer, the pinned oracle header and (for the transcript) the packed
# image, so their digests are pinned like the image's.  The parity counts and
# every engine command latency span (held cmd_valid to cmd_done, in engine
# cycles; these include the engine's own handshakes and are not the F2
# lane-level figures) are pinned exactly, as are the protocol counts, the
# spans the protocol testbench measures on the wire, and the synth_ecp5 cells
# and nextpnr-ecp5 packed counts of the protocol board top.  ECP5 cells,
# never an iCE40 LC; a routed netlist at the constraint, not a physical
# validation.  `f2_gate.py numbers-f6` prints the block from an arm build's
# artifacts.
EXPECTED_ENGINE = {
    "vectors": {
        "count": 1894,
        "tokens": 390
    },
    "vectors_sha256": "1a22cf0fbe7a8c7811e7e71428f0becb5b92bc403867f25c3311d05c34cae87b",
    "parity": {
        "vectors": 1894,
        "lane": 1380,
        "round": 36,
        "ln": 118,
        "quant": 123,
        "matvec": 117,
        "attn": 79,
        "token": 32,
        "run": 9,
        "faults": 25,
        "degenerate": 4,
        "trace_tokens": 390,
        "sim_cycles": 605132260
    },
    "spans": {
        "attn_fault": [
            5,
            5
        ],
        "attn_nk1": [
            28445,
            28445
        ],
        "attn_nk2": [
            62223,
            62287
        ],
        "attn_nk3": [
            95249,
            95657
        ],
        "attn_nk4": [
            128171,
            128411
        ],
        "attn_nk5": [
            148574,
            148574
        ],
        "attn_nk6": [
            186077,
            194871
        ],
        "attn_nk7": [
            176509,
            228361
        ],
        "lane_fp_div": [
            29,
            8581
        ],
        "lane_fp_mul": [
            143,
            143
        ],
        "lane_inv_sqrt": [
            18,
            3231
        ],
        "lane_op6": [
            12,
            12
        ],
        "lane_op7": [
            12,
            12
        ],
        "lane_safe_exp": [
            18,
            3935
        ],
        "lane_wide_div": [
            29,
            6565
        ],
        "lane_wide_mul": [
            133,
            133
        ],
        "ln128": [
            39009,
            39099
        ],
        "ln32": [
            9015,
            12123
        ],
        "ln32_affine": [
            13687,
            16795
        ],
        "matvec128x3": [
            524,
            524
        ],
        "matvec128x32": [
            5637,
            5733
        ],
        "matvec128x5": [
            885,
            900
        ],
        "matvec32x12": [
            893,
            893
        ],
        "matvec32x128": [
            9477,
            9477
        ],
        "matvec32x17": [
            1212,
            1212
        ],
        "matvec32x255": [
            18110,
            18110
        ],
        "matvec32x32": [
            2373,
            2469
        ],
        "matvec32x4": [
            289,
            301
        ],
        "matvec32x6": [
            431,
            467
        ],
        "matvec32x8": [
            597,
            597
        ],
        "matvec32x96": [
            7109,
            7109
        ],
        "matvec_fault": [
            5,
            316
        ],
        "quant128": [
            34604,
            35132
        ],
        "quant32": [
            12388,
            21100
        ],
        "run_fault": [
            1,
            10
        ],
        "run_n16": [
            67762472,
            67775010
        ],
        "run_n64": [
            273067590,
            273067590
        ],
        "run_n8": [
            33553064,
            33558328
        ],
        "token": [
            827479,
            1426355
        ],
        "token_fault": [
            9,
            9
        ]
    },
    "frame": {
        "cases": 58,
        "crc": 194,
        "discards": 9,
        "escapes": 136
    },
    "protocol_vectors_sha256": "a924882c5f2fedfcb3f9b2320dd13ce9801864d690a8cf3b30baeaa60bf9f897",
    "protocol_written": {
        "cases": 125,
        "frames": 475,
        "wire_bytes": 36514
    },
    "protocol": {
        "cases": 125,
        "frames": 475,
        "errors": 63,
        "discards": 9,
        "runs": 6,
        "replays": 1,
        "aborts": 2,
        "token_checks": 20,
        "fails": 0,
        "handshake_k": 2,
        "sim_cycles": 568039086
    },
    "protocol_spans": {
        "chunk_ack_latency": [
            295,
            7731
        ],
        "run_w8": [
            33553066,
            33553066
        ],
        "run_w16": [
            67762474,
            67762474
        ],
        "run_w64": [
            273067592,
            273067592
        ]
    },
    "synthesis": {
        "engine": {
            "lut4": 11191,
            "ccu2c": 1546,
            "pfumx": 1187,
            "l6mux21": 28,
            "flip_flops": 6343,
            "ebr": 35,
            "dsp": 1
        }
    },
    "routes": {
        "seed1-a": {
            "comb": 14823,
            "flip_flops": 6343,
            "ebr": 35,
            "dsp": 1,
            "lutram": 0,
            "io": 8,
            "clock_buffers": 1,
            "fmax_mhz": 54.9
        },
        "seed1-b": {
            "comb": 14823,
            "flip_flops": 6343,
            "ebr": 35,
            "dsp": 1,
            "lutram": 0,
            "io": 8,
            "clock_buffers": 1,
            "fmax_mhz": 54.9
        },
        "seed2": {
            "comb": 14823,
            "flip_flops": 6343,
            "ebr": 35,
            "dsp": 1,
            "lutram": 0,
            "io": 8,
            "clock_buffers": 1,
            "fmax_mhz": 53.33
        }
    },
    "bitstream_sha256": {
        "seed1-a": "f29f1cf20d66ff6f9f52f695ccf9264c4934433dc41f096bf2beb3b97d3f2a23",
        "seed1-b": "f29f1cf20d66ff6f9f52f695ccf9264c4934433dc41f096bf2beb3b97d3f2a23",
        "seed2": "125abbf946c1faad9023925fe4e5cf477828216e0c41b70b44ff356c46a19596"
    }
}

# Tool identity.  check() resolves each name on PATH again, re-runs its
# version command and re-hashes the binary; the evidence's copy must agree with
# what is live, not the other way round.  The tools that shape an arm's
# numbers have their version line pinned here as well; the Homebrew
# nextpnr-ice40 build reports an empty version string, so its line is pinned
# verbatim and its binary is bound by hash.  Python, the C++ compiler and git
# are recorded and hash-bound but their versions are not pinned: the parity
# result is defined by the oracle header, not by the compiler that built the
# testbench.  Each arm records only the tools it runs (TOOL_SETS).
TOOLS = {
    "python": (sys.executable, ["--version"]),
    "cc": (os.environ.get("CC", "cc"), ["--version"]),
    "c++": (os.environ.get("CXX", "c++"), ["--version"]),
    "git": ("git", ["--version"]),
    "yosys": ("yosys", ["-V"]),
    "nextpnr-ice40": ("nextpnr-ice40", ["--version"]),
    "verilator": ("verilator", ["--version"]),
    # IceStorm's icepack has no version flag; -h is textual while invoking
    # it without arguments emits a binary bitstream to stdout.
    "icepack": ("icepack", ["-h"]),
    "nextpnr-ecp5": ("nextpnr-ecp5", ["--version"]),
    "ecppack": ("ecppack", ["--version"]),
}
PINNED_TOOL_VERSIONS = {
    "yosys": "Yosys 0.68+post (git sha1 c12172fbae8af5e20f6fb52e3d4e92d56ed587b6",
    "nextpnr-ice40":
        '"nextpnr-ice40" -- Next Generation Place and Route (Version )',
    "verilator": "Verilator 5.050",
    "icepack": "Usage: icepack [options] [input-file [output-file]]",
    "nextpnr-ecp5":
        '"nextpnr-ecp5" -- Next Generation Place and Route (Version nextpnr-0.11.1)',
    "ecppack": "Project Trellis ecppack Version 1.4",
}
# The one development-only opt-out from the version pins above, and the only
# environment variable this file reads besides CC and CXX.  Set it to any
# value other than the empty string or "0" and the three producers -- build,
# build-ecp5 and build-f6 -- warn on a version mismatch instead of stopping,
# report rather than assert the numbers the mismatched tools determine (see
# PinPolicy), and tag their result line `tools=unpinned`.  Nothing else honors
# it: the assertion gates and the tamper harnesses refuse to run at all while
# it is set, and refuse a record carrying the marker a producer writes under
# it, because a number produced by a different toolchain is a different number
# (ports/fpga/EVIDENCE.md, "Two tiers of reproduction").
UNPINNED_TOOLS_ENV = "BITGPT_ALLOW_UNPINNED_TOOLS"
# The fields a producer adds to its evidence when it waived a version pin.
# Their presence is the record's own statement that it is a tier-1 artifact,
# independent of the environment and of the recorded version strings.
UNPINNED_RECORD_KEYS = ("tools_unpinned", "unpinned_tools", "unpinned_reported")
TOOL_SETS = {
    "f2": ("python", "cc", "c++", "git", "yosys", "nextpnr-ice40", "verilator",
           "icepack"),
    "ecp5": ("python", "cc", "c++", "git", "yosys", "nextpnr-ecp5", "verilator",
             "ecppack"),
    ENGINE_ARM: ("python", "cc", "c++", "git", "yosys", "nextpnr-ecp5",
                 "verilator", "ecppack"),
}

# Which fields of a route report the design fixes rather than the router.
# `io` is the top level's own pin list under the constraints file, and
# `lutram` is the memory rule's "no distributed RAM", pinned at zero.  Those
# stay asserted on every toolchain; every other field of a route -- the packed
# cell counts, the clock buffers, the Fmax -- is what this particular tool
# build decided, and PinPolicy reports it when that build is not the pinned
# one.
ICE40_DESIGN_ROUTE_KEYS = ("io",)
ECP5_DESIGN_ROUTE_KEYS = ("lutram", "io")

ROUTE_LABELS = ("seed1-a", "seed1-b", "seed2")
# Which netlist each strict route consumes: the two seed-1 routes take the two
# independent full syntheses and must pack byte-identical bitstreams.
ROUTE_CONFIGS = (
    ("seed1-a", 1, "full-run1"),
    ("seed1-b", 1, "full-run2"),
    ("seed2", 2, "full-run2"),
)


class GateError(RuntimeError):
    pass


def relative(path: Path) -> str:
    return path.relative_to(ROOT).as_posix()


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def git(*args: str) -> str:
    result = subprocess.run(
        ["git", *args], cwd=ROOT, text=True, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, check=False)
    if result.returncode:
        raise GateError(f"git {' '.join(args)} failed: {result.stderr.strip()}")
    return result.stdout.strip()


def expect(label: str, actual, expected) -> None:
    if actual != expected:
        raise GateError(f"{label} is {actual!r}, pinned at {expected!r}")


class PinPolicy:
    """Which class of pin the run in progress enforces, chosen once at its
    start.

    ports/fpga/EVIDENCE.md, "Two tiers of reproduction", divides what a
    producer establishes in three.  Everything the oracle and the design
    determine -- input hashes, the image identity, parity counts, simulated
    latencies and cycle counts, the pack check, the protocol case and frame
    counts -- is asserted on every run, and so is every threshold that does
    not depend on the exact tool build: the named device and its capacities,
    the probe's utilization ceiling, the clock constraint each route has to
    meet, the memory rule, and the determinism of two same-seed builds.  The
    third class is the numbers synthesis and place-and-route decide: cell and
    packed counts, Fmax and bitstream digests.  Those are asserted against
    their pins only when the pinned toolchain produced them.  On any other
    toolchain they are recorded here instead and reported live, because a
    different tool build is entitled to a different number and a producer that
    stopped on the first one could not run the flow through at all.

    A pinned run makes exactly the same expect() calls, with the same labels
    and in the same order, that it made before this class existed.
    """

    def __init__(self, unpinned: bool = False) -> None:
        self.unpinned = unpinned
        self.reported: dict[str, dict] = {}

    def expect(self, label: str, actual, expected) -> None:
        if not self.unpinned:
            expect(label, actual, expected)
            return
        self.reported[label] = {"actual": actual, "pinned": expected}


# The policy in force.  Pinned unless a producer's own live_tools() waived a
# version mismatch; set_pin_policy() is called from start_build() and from
# open_evidence(), and from nowhere else.
PINS = PinPolicy()


def set_pin_policy(unpinned: bool) -> PinPolicy:
    """Choose the policy for this run and forget any earlier one.  The
    asserters pass False without exception: a gate that is not enforcing a pin
    is not a gate."""
    global PINS
    PINS = PinPolicy(unpinned)
    return PINS


def expect_tool(label: str, actual, expected) -> None:
    """A number the synthesis or place-and-route tool determines: asserted
    against its pin on the pinned toolchain, recorded and reported on any
    other (PinPolicy)."""
    PINS.expect(label, actual, expected)


def tool_record(name: str) -> dict[str, str]:
    """Resolve a tool by name on PATH now and describe the live binary."""
    command, version_args = TOOLS[name]
    executable = shutil.which(command)
    if executable is None:
        raise GateError(f"required tool not found: {name} ({command})")
    resolved = Path(executable).resolve()
    # Invoked by the same name the command plan uses, so a tool that echoes
    # its argv[0] in its version text (icepack) reports a path-free line.
    result = subprocess.run(
        [command, *version_args], cwd=ROOT, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    return {
        "path": str(resolved),
        "sha256": sha256(resolved),
        "version": lines[0].strip() if lines else "no version output",
    }


def unpinned_tools_allowed() -> bool:
    """True when the environment opts this run out of the version pins."""
    return os.environ.get(UNPINNED_TOOLS_ENV, "").strip() not in ("", "0")


def unpinned_versions(tools: dict[str, dict[str, str]]) -> list[str]:
    """The arm's tools whose version line does not start with its pin, in the
    order PINNED_TOOL_VERSIONS lists them."""
    return [name for name, prefix in PINNED_TOOL_VERSIONS.items()
            if name in tools and not tools[name]["version"].startswith(prefix)]


def version_mismatch(name: str, version: str) -> str:
    """What to say about one tool whose version is not the pinned one."""
    return (
        f"{name} reports {version!r}, the gated numbers were produced by "
        f"{PINNED_TOOL_VERSIONS[name]!r}; every gated resource and timing "
        f"number requires the pinned versions, and this build is not one of "
        f"them (ports/fpga/EVIDENCE.md, \"Two tiers of reproduction\"). To "
        f"run the producer anyway, for a tier-1 flow reproduction whose cell "
        f"counts, Fmax and bitstream hashes will differ, set "
        f"{UNPINNED_TOOLS_ENV}=1; the assertion gates and the tamper "
        f"harnesses never accept it")


def live_tools(allow_unpinned: bool = False) -> dict[str, dict[str, str]]:
    """Resolve, hash and version every tool this arm runs.

    A version that is not the pinned one stops the run, because the numbers
    the gates publish are that toolchain's numbers.  The three producers pass
    allow_unpinned=True when UNPINNED_TOOLS_ENV is set, and then each
    mismatch is one warning on stderr and the run continues under the reported
    half of PinPolicy; no other caller in this file ever passes it.
    """
    tools = {name: tool_record(name) for name in TOOL_SETS[ARM]}
    for name in unpinned_versions(tools):
        message = version_mismatch(name, tools[name]["version"])
        if not allow_unpinned:
            raise GateError(message)
        print(f"warning: {message}", file=sys.stderr)
    return tools


def tools_suffix(tools: dict[str, dict[str, str]]) -> str:
    """The producer result line's trailing ` tools=unpinned`, present when and
    only when a version mismatch was waived -- the same condition that
    puts PinPolicy in its reported half.  A producer run on the pinned
    toolchain prints the line it has always printed, whether or not
    UNPINNED_TOOLS_ENV happens to be set."""
    return " tools=unpinned" if unpinned_versions(tools) else ""


def refuse_unpinned_record(evidence: dict) -> None:
    """Refuse a record a producer wrote after waiving a version pin.

    The marker is the record's own, so this refusal holds without the
    environment variable being set now and without reading a version string:
    verify_tools() refuses the variable and live_tools() refuses the versions,
    and this refuses the artifact those two produced.
    """
    marked = [key for key in UNPINNED_RECORD_KEYS if key in evidence]
    if marked:
        raise GateError(
            f"the evidence is marked {marked[0]}: it was produced with "
            f"unpinned tools, and its cell counts, Fmax and bitstream hashes "
            f"are that toolchain's rather than the pinned ones. The assertion "
            f"gate publishes tier-2 numbers only; re-run the producer on the "
            f"pinned toolchain (ports/fpga/EVIDENCE.md, \"Two tiers of "
            f"reproduction\")")


def verify_tools(recorded: dict) -> dict[str, dict[str, str]]:
    """The evidence names no tool; this file does.  Every tool is resolved
    again, re-hashed and re-versioned, and the evidence's record must be the
    binary that is live now."""
    if unpinned_tools_allowed():
        raise GateError(
            f"{UNPINNED_TOOLS_ENV} is set, and the assertion gate never runs "
            f"with unpinned tools: it is a producer-only development switch. "
            f"Unset it and produce the evidence on the pinned toolchain "
            f"(ports/fpga/EVIDENCE.md, \"Two tiers of reproduction\")")
    live = live_tools()
    expect("recorded tool set", sorted(recorded), sorted(TOOL_SETS[ARM]))
    for name, record in live.items():
        recorded_entry = recorded[name]
        if recorded_entry.get("sha256") != record["sha256"]:
            raise GateError(
                f"{name} on PATH is not the binary that produced the evidence")
        expect(f"recorded {name} version", recorded_entry.get("version"),
               record["version"])
        expect(f"recorded {name} path", recorded_entry.get("path"),
               record["path"])
    return live


def verify_pinned_inputs() -> None:
    """Code-pinned content of every input, checked against the working tree."""
    expect("pinned input set", sorted(PINNED_INPUT_HASHES),
           [path for path in required_input_paths() if path != SELF])
    for path, expected in PINNED_INPUT_HASHES.items():
        target = ROOT / path
        if not target.is_file():
            raise GateError(f"pinned input missing: {path}")
        actual = sha256(target)
        if actual != expected:
            raise GateError(
                f"pinned input changed: {path} is {actual}, pinned at "
                f"{expected}; move PINNED_INPUT_HASHES in a reviewed commit "
                f"(f2_gate.py pins prints the table)")
    for path, expected in DIRECT_DONOR_HASHES.items():
        if sha256(ROOT / path) != expected:
            raise GateError(f"donor provenance pin failed: {path}")
    for path, expected in FORK_HASHES.items():
        if sha256(ROOT / path) != expected:
            raise GateError(f"reviewed donor fork changed: {path}")


def run_command(label: str, argv: list[str], records: list[dict]) -> str:
    log_path = BUILD / f"{label}.log"
    started = time.monotonic()
    result = subprocess.run(
        argv, cwd=ROOT, text=True, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, check=False)
    elapsed = time.monotonic() - started
    log_path.write_text(result.stdout, encoding="utf-8")
    record = {
        "label": label,
        "argv": argv,
        "exit_code": result.returncode,
        "elapsed_seconds": round(elapsed, 6),
        "log": relative(log_path),
        "log_sha256": sha256(log_path),
    }
    records.append(record)
    print(f"F2_COMMAND label={label} exit={result.returncode} "
          f"seconds={elapsed:.3f}")
    if result.returncode:
        tail = "\n".join(result.stdout.splitlines()[-30:])
        raise GateError(f"{label} failed\n{tail}")
    return result.stdout


def identity_header() -> dict:
    identity = json.loads(IDENTITY_FILE.read_text(encoding="utf-8"))
    for key, expected in EXPECTED_IDENTITY.items():
        if identity.get(key) != expected:
            raise GateError(
                f"image identity {key}={identity.get(key)!r}, expected {expected!r}")
    header = BUILD / "include/bitgpt_image_identity.vh"
    header.parent.mkdir(parents=True, exist_ok=True)
    header.write_text(
        "// Generated by ports/fpga/tools/f2_gate.py from image_identity.json.\n"
        f"`define BITGPT_IMAGE_BYTES 32'd{identity['image_bytes']}\n"
        f"`define BITGPT_IMAGE_SHA256 256'h{identity['image_sha256']}\n"
        f"`define BITGPT_FINGERPRINT 64'h{identity['fingerprint']}\n",
        encoding="ascii")
    return identity


def protocol_manifest() -> str:
    """The device's identity manifest, one ASCII line with its newline."""
    identity = json.loads(IDENTITY_FILE.read_text(encoding="utf-8"))
    return (
        "int-bitgpt-protocol/1.0"
        f" model={identity['model_id']}"
        f" image_sha256={identity['image_sha256']}"
        f" image_bytes={identity['image_bytes']}"
        f" fingerprint={identity['fingerprint']}"
        f" clock_hz={PROTOCOL_CLOCK_HZ}"
        f" baud={PROTOCOL_BAUD}\n")


def protocol_build_id() -> str:
    """The first eight bytes of SHA-256 over the manifest, re-derived."""
    digest = hashlib.sha256(protocol_manifest().encode("ascii")).hexdigest()
    build_id = digest[:16]
    if build_id != EXPECTED_BUILD_ID:
        raise GateError(
            f"protocol build id is {build_id}, pinned at {EXPECTED_BUILD_ID}; "
            f"the image identity and the pin must move in the same reviewed "
            f"commit")
    return build_id


def protocol_ids_header() -> str:
    """Write the device's build-id include beside the image identity."""
    build_id = protocol_build_id()
    header = BUILD / "include/bitgpt_protocol_ids.vh"
    header.parent.mkdir(parents=True, exist_ok=True)
    header.write_text(
        "// Generated by ports/fpga/tools/f2_gate.py from image_identity.json.\n"
        "// build id: the first eight bytes of the SHA-256 over the manifest text\n"
        f"// {protocol_manifest()}"
        f"`define BITGPT_BUILD_ID 64'h{build_id}\n",
        encoding="ascii")
    return build_id


def yosys_script(top: str, sources: list[str], output: Path,
                 use_dsp: bool, includes: tuple[str, ...] = ()) -> str:
    read = "read_verilog -sv -I " + relative(BUILD / "include") + \
        "".join(f" -I {directory}" for directory in includes) + " " + \
        " ".join(sources)
    dsp = " -dsp" if use_dsp else ""
    return (f"{read}; synth_ice40 -top {top}{dsp} "
            f"-json {relative(output)}; stat")


def yosys_ecp5_script(top: str, sources: list[str], output: Path,
                      defines: tuple[str, ...]) -> str:
    """synth_ecp5 with its defaults: block RAM and DSP inference on, so the
    byte-masked bitgpt_ebr64 array becomes DP16KD blocks and the lane's
    multiplier a MULT18X18D, exactly what the numbers report."""
    read = "read_verilog -sv -I " + relative(BUILD / "include") + \
        " -I ports/fpga/rtl" + "".join(f" {define}" for define in defines) + \
        " " + " ".join(sources)
    return f"{read}; synth_ecp5 -top {top} -json {relative(output)}; stat"


def image_plan() -> list[tuple[str, list[str]]]:
    """Pack the image inside the build and write its ROM hex: the Makefile's
    own terms for pack_model, so the gate's image is the release image and
    IMAGE_HEX fails closed if it is not.  Shared by the arms that hash it."""
    image_dir = BUILD / "image"
    image = relative(image_dir / "model_image.bin")
    rom_hex = relative(BUILD / "rom/model_image.hex")
    return [
        ("cc-pack-model",
         [TOOLS["cc"][0], "-O2", "-std=c11", "-D_POSIX_C_SOURCE=200809L",
          "-fwrapv", "-Wall", "-Wextra", "-Iinclude",
          "-o", relative(BUILD / "pack_model"), PACK_MODEL_SOURCE]),
        ("pack-model", [relative(BUILD / "pack_model"), relative(image_dir)]),
        ("image-hex", ["python3", IMAGE_HEX_TOOL, image,
                       "ports/fpga/image_identity.json", rom_hex]),
    ]


def command_plan() -> list[tuple[str, list[str]]]:
    """The exact command sequence, in order, with the exact argv.  build()
    runs it and check() compares the recorded argv against it, so evidence
    cannot omit a step, reorder one, or claim different flags."""
    lint = [
        "verilator", "--lint-only", "--timing", "-Wall",
        "-Wno-DECLFILENAME", "-Wno-UNUSEDSIGNAL", "-Wno-UNUSEDPARAM",
    ]
    include = "-I" + relative(BUILD / "include")
    sim_dir = BUILD / "sim"
    plan: list[tuple[str, list[str]]] = [
        ("verilator-lint",
         [*lint, "--top-module", "bitgpt_fixed_math_lane", *LANE_SOURCES]),
        # The fit top, the SPRAM adapter and the EBR bank are synthesised, so
        # they are linted too. SYNCASYNCNET is waived for one reason: it fires
        # on the donor reset synchroniser's release pipe, where flopping the
        # same signal asynchronously and synchronously is the whole point of
        # the circuit, and the donor copy is pinned by DIRECT_DONOR_HASHES and
        # must not be edited.
        ("verilator-lint-top",
         [*lint, "-Wno-SYNCASYNCNET", include,
          "--top-module", FIT_TOP, *LINT_SOURCES]),
        # -fwrapv and include/ are the oracle's own build terms: the testbench
        # includes fp_math.h so its expected values come from the pinned
        # header rather than from a table that could drift away from it.  The
        # include path is relative to the Verilator object directory so the
        # recorded argv does not depend on where the checkout lives.
        ("verilator-build",
         ["verilator", "--cc", "--exe", "--build", "--timing", "-Wall",
          "-Wno-DECLFILENAME", "-Wno-UNUSEDSIGNAL", "-Wno-UNUSEDPARAM",
          "--top-module", SIM_TOP, "--Mdir", relative(sim_dir),
          "-CFLAGS", "-std=c++17 -O2 -fwrapv -I" +
          os.path.relpath(ROOT / "include", sim_dir),
          *SIM_SOURCES, TESTBENCH]),
        ("verilator-smoke", [relative(sim_dir / f"V{SIM_TOP}")]),
    ]
    for label, (top, sources, use_dsp) in BLOCKS.items():
        plan.append((f"yosys-block-{label}", [
            "yosys", "-p",
            yosys_script(top, sources, BUILD / f"block-{label}.json", use_dsp)]))
    for run in (1, 2):
        plan.append((f"yosys-full-run{run}", [
            "yosys", "-p",
            yosys_script(FIT_TOP, FULL_SOURCES, BUILD / f"full-run{run}.json",
                         True)]))
    for label, seed, design in ROUTE_CONFIGS:
        asc = BUILD / f"route-{label}.asc"
        plan.append((f"nextpnr-{label}", [
            "nextpnr-ice40", "--up5k", "--package", "sg48",
            "--json", relative(BUILD / f"{design}.json"), "--pcf", PCF,
            "--asc", relative(asc), "--freq", f"{CONSTRAINT_MHZ:g}",
            "--seed", str(seed),
            "--report", relative(BUILD / f"route-{label}.json")]))
        plan.append((f"icepack-{label}", [
            "icepack", relative(asc), relative(BUILD / f"route-{label}.bin")]))
    plan += model_end_plan()
    return plan


def model_end_plan() -> list[tuple[str, list[str]]]:
    """The MODEL_END arm: pack the image inside the build, then simulate,
    synthesise and route the SHA-256/comparator/UART probe."""
    include = "-I" + relative(BUILD / "include")
    image = relative(BUILD / "image/model_image.bin")
    rom_hex = relative(BUILD / "rom/model_image.hex")
    strict = ["verilator", "-Wall", "-Wno-DECLFILENAME", "-Wno-SYNCASYNCNET"]
    plan: list[tuple[str, list[str]]] = image_plan() + [
        # No UNUSED waivers for this arm: its modules fold every spare bit.
        ("verilator-lint-model-end",
         [*strict, "--lint-only", "-Iports/fpga/rtl", include,
          "--top-module", MODEL_END_TOP, *MODEL_END_FIT_SOURCES]),
    ]
    for name, (top, sources, testbench, overrides, run_args) in MODEL_END_SIMS.items():
        sim_dir = BUILD / f"sim-{name}"
        executable = sim_dir / Path(testbench).stem
        defines = [f'-DBITGPT_ROM_HEX="{rom_hex}"'] if name.endswith("icepi") else []
        plan.append((f"verilator-build-{name}",
                     [*strict, "--cc", "--exe", "--build", "-O2",
                      "-Iports/fpga/rtl", include, *defines,
                      "--Mdir", relative(sim_dir), "--top-module", top,
                      *overrides, *sources, testbench, "-o", executable.name]))
        args = [image if arg == IMAGE else
                EXPECTED_IDENTITY["image_sha256"] if arg == "@image_sha256" else arg
                for arg in run_args]
        plan.append((f"verilator-{name}-sim", [relative(executable), *args]))
    for label, (top, sources) in MODEL_END_BLOCKS.items():
        plan.append((f"yosys-block-{label}", [
            "yosys", "-p",
            yosys_script(top, sources, BUILD / f"block-{label}.json", False,
                         ("ports/fpga/rtl",))]))
    for run in (1, 2):
        plan.append((f"yosys-model-end-run{run}", [
            "yosys", "-p",
            yosys_script(MODEL_END_TOP, MODEL_END_FIT_SOURCES,
                         BUILD / f"model-end-run{run}.json", False,
                         ("ports/fpga/rtl",))]))
    for label, seed, design in MODEL_END_ROUTE_CONFIGS:
        asc = BUILD / f"route-model-end-{label}.asc"
        plan.append((f"nextpnr-model-end-{label}", [
            "nextpnr-ice40", "--up5k", "--package", "sg48",
            "--json", relative(BUILD / f"{design}.json"), "--pcf", PCF,
            "--asc", relative(asc), "--freq", f"{CONSTRAINT_MHZ:g}",
            "--seed", str(seed),
            "--report", relative(BUILD / f"route-model-end-{label}.json")]))
        plan.append((f"icepack-model-end-{label}", [
            "icepack", relative(asc),
            relative(BUILD / f"route-model-end-{label}.bin")]))
    return plan


def ecp5_plan() -> list[tuple[str, list[str]]]:
    """The ECP5 arm: lint the probe under the EBR define, run the blocks
    testbench against the footprint-sized adapter, pack the image, synthesise
    the probe twice and the two Icepi test tops once with synth_ecp5, route
    every netlist strictly on the Icepi Zero LPF (50 MHz) and pack each
    bitstream.  build_ecp5() runs it; check_ecp5() compares the recorded argv
    against it."""
    lint = [
        "verilator", "--lint-only", "--timing", "-Wall",
        "-Wno-DECLFILENAME", "-Wno-UNUSEDSIGNAL", "-Wno-UNUSEDPARAM",
    ]
    include = "-I" + relative(BUILD / "include")
    sim_dir = BUILD / "sim"
    rom_hex = relative(BUILD / "rom/model_image.hex")
    plan: list[tuple[str, list[str]]] = [
        # Same waivers as the iCE40 fit-top lint: the wrapper contains the fit
        # top, whose tied-off ports the waivers exist for.
        ("verilator-lint-ecp5-probe",
         [*lint, "-Wno-SYNCASYNCNET", include, ECP5_DEFINE,
          "--top-module", ECP5_TOP, *ECP5_PROBE_SOURCES]),
        # The same testbench and sim top as the iCE40 arm, under the define;
        # the testbench reads the footprint from the sim top and adds the
        # bounds-fault cases only where a bound exists.
        ("verilator-build",
         ["verilator", "--cc", "--exe", "--build", "--timing", "-Wall",
          "-Wno-DECLFILENAME", "-Wno-UNUSEDSIGNAL", "-Wno-UNUSEDPARAM",
          ECP5_DEFINE, "--top-module", SIM_TOP, "--Mdir", relative(sim_dir),
          "-CFLAGS", "-std=c++17 -O2 -fwrapv -I" +
          os.path.relpath(ROOT / "include", sim_dir),
          *ECP5_SIM_SOURCES, TESTBENCH]),
        ("verilator-smoke", [relative(sim_dir / f"V{SIM_TOP}")]),
    ] + image_plan()
    for design, (top, sources, defines) in ECP5_DESIGNS.items():
        resolved = tuple(f'-DBITGPT_ROM_HEX="{rom_hex}"' if define == ROM_HEX
                         else define for define in defines)
        for run in ECP5_SYNTHESIS_RUNS[design]:
            plan.append((f"yosys-ecp5-{design}-run{run}", [
                "yosys", "-p",
                yosys_ecp5_script(top, sources, BUILD / f"{design}-run{run}.json",
                                  resolved)]))
    for label, seed, design in ECP5_ROUTE_CONFIGS:
        config = BUILD / f"route-{label}.cfg"
        plan.append((f"nextpnr-ecp5-{label}", [
            "nextpnr-ecp5", "--25k", "--package", "CABGA256", "--speed", "6",
            "--json", relative(BUILD / f"{design}.json"), "--lpf", LPF,
            "--textcfg", relative(config), "--seed", str(seed),
            "--report", relative(BUILD / f"route-{label}.json")]))
        plan.append((f"ecppack-{label}", [
            "ecppack", "--compress", relative(config),
            relative(BUILD / f"route-{label}.bit")]))
    return plan


def engine_plan() -> list[tuple[str, list[str]]]:
    """The engine arm: compile the vector producer against the pinned oracle
    header and run it twice -- once for the engine vectors, once for the
    host/device protocol transcript against the packed image -- pack the
    release image inside the build and check the producer's ternary packing
    word for word against its payload, lint the engine sim top, the engine's
    Icepi fit top, the protocol sim top and the protocol board top, build and
    run the engine simulation over the vectors and the protocol simulation
    over the transcript at the pinned serial divisor, synthesise the protocol
    board top twice with synth_ecp5, route every netlist strictly on the Icepi
    Zero LPF (50 MHz) and pack each bitstream.  The vectors carry the tensors
    they need and the testbench loads them through the debug port; the pack
    check is what ties the vectors' packing to the image the sequencer will
    read, and the transcript pins the image identity the device answers
    with."""
    lint = [
        "verilator", "--lint-only", "--timing", "-Wall",
        "-Wno-DECLFILENAME", "-Wno-UNUSEDSIGNAL", "-Wno-UNUSEDPARAM",
    ]
    sim_dir = BUILD / "sim"
    protocol_sim_dir = BUILD / "sim-protocol"
    frame_sim_dir = BUILD / "sim-frame"
    vectors = relative(BUILD / ENGINE_VECTORS)
    protocol_vectors = relative(BUILD / ENGINE_PROTOCOL_VECTORS)
    includes = ["-Iports/fpga/rtl", "-I" + relative(BUILD / "include")]
    plan: list[tuple[str, list[str]]] = [
        # The Makefile's own terms for the producer; -Wno-unused-function
        # because the pinned header defines gelu and truth, which the oracle's
        # binaries use and the producer does not.
        ("cc-fpga-vectors",
         [TOOLS["cc"][0], "-O2", "-std=c11", "-D_POSIX_C_SOURCE=200809L",
          "-fwrapv", "-Wall", "-Wextra", "-Wno-unused-function", "-Iinclude",
          "-o", relative(BUILD / "fpga_vectors"), ENGINE_VECTORS_SOURCE]),
        ("fpga-vectors",
         [relative(BUILD / "fpga_vectors"), ENGINE_ARM, vectors]),
    ] + image_plan() + [
        # the transcript pins the identity of the image it was produced
        # against, so the image is a prerequisite and not a caller's choice
        ("fpga-vectors-protocol",
         [relative(BUILD / "fpga_vectors"), f"{ENGINE_ARM}-protocol",
          protocol_vectors, "--image",
          relative(BUILD / "image/model_image.bin")]),
        ("pack-check",
         [relative(BUILD / "fpga_vectors"), "pack-check",
          relative(BUILD / "image/model_image.bin")]),
        # The engine and its units reset asynchronously like the lane, so the
        # sim top lints without the SYNCASYNCNET waiver; the fit top needs it
        # for the donor reset synchroniser, as the F2 tops do.
        ("verilator-lint-engine-sim",
         [*lint, "--top-module", ENGINE_SIM_TOP, *ENGINE_SIM_SOURCES]),
        ("verilator-lint-engine-top",
         [*lint, "-Wno-SYNCASYNCNET", "--top-module", ENGINE_LINT_TOP,
          *ENGINE_LINT_TOP_SOURCES]),
        # the protocol device reads the generated identity and build-id
        # includes, so both lints carry the build's include directory
        ("verilator-lint-protocol-sim",
         [*lint, "-Wno-SYNCASYNCNET", *includes,
          "--top-module", ENGINE_PROTOCOL_SIM_TOP,
          *ENGINE_PROTOCOL_SIM_SOURCES]),
        ("verilator-lint-protocol-top",
         [*lint, "-Wno-SYNCASYNCNET", *includes,
          "--top-module", ENGINE_TOP, *ENGINE_FIT_SOURCES]),
        ("verilator-build",
         ["verilator", "--cc", "--exe", "--build", "--timing", "-Wall",
          "-Wno-DECLFILENAME", "-Wno-UNUSEDSIGNAL", "-Wno-UNUSEDPARAM",
          "--top-module", ENGINE_SIM_TOP, "--Mdir", relative(sim_dir),
          "-CFLAGS", "-std=c++17 -O2 -fwrapv",
          *ENGINE_SIM_SOURCES, ENGINE_TESTBENCH]),
        # the token and run vectors run on the packed image, which the
        # testbench loads into the footprint through the debug port
        ("verilator-smoke", [relative(sim_dir / f"V{ENGINE_SIM_TOP}"), vectors,
                             relative(BUILD / "image/model_image.bin")]),
        # the protocol simulation drives a bit-banged serial line at the
        # divisor PROTOCOL.md pins for the board, so the testbench and the
        # device must agree on it: -G sets the device, -D sets the host
        ("verilator-build-protocol",
         ["verilator", "--cc", "--exe", "--build", "--timing", "-Wall",
          "-Wno-DECLFILENAME", "-Wno-UNUSEDSIGNAL", "-Wno-UNUSEDPARAM",
          "-Wno-SYNCASYNCNET", *includes,
          "--top-module", ENGINE_PROTOCOL_SIM_TOP,
          f"-GCLKS_PER_BIT={ENGINE_PROTOCOL_CLKS_PER_BIT}",
          "--Mdir", relative(protocol_sim_dir),
          "-CFLAGS",
          "-std=c++17 -O2 -fwrapv "
          f"-D{ENGINE_TAG}_CLKS_PER_BIT={ENGINE_PROTOCOL_CLKS_PER_BIT}",
          *ENGINE_PROTOCOL_SIM_SOURCES, ENGINE_PROTOCOL_TESTBENCH]),
        ("verilator-protocol",
         [relative(protocol_sim_dir / f"V{ENGINE_PROTOCOL_SIM_TOP}"),
          protocol_vectors]),
        # The transport layer on its own, over the same wire and at the same
        # divisor: the CRC's two known answers, the escape cases and every
        # discard obligation of PROTOCOL.md, which a transcript of
        # well-formed traffic cannot reach.  The blocks are the ones the
        # protocol device instantiates, so this is the same RTL, unwrapped.
        ("verilator-lint-frame-sim",
         [*lint, "--top-module", ENGINE_FRAME_SIM_TOP,
          *ENGINE_FRAME_SIM_SOURCES]),
        ("verilator-build-frame",
         ["verilator", "--cc", "--exe", "--build", "--timing", "-Wall",
          "-Wno-DECLFILENAME", "-Wno-UNUSEDSIGNAL", "-Wno-UNUSEDPARAM",
          "--top-module", ENGINE_FRAME_SIM_TOP,
          f"-GCLKS_PER_BIT={ENGINE_PROTOCOL_CLKS_PER_BIT}",
          "--Mdir", relative(frame_sim_dir),
          "-CFLAGS",
          "-std=c++17 -O2 -fwrapv "
          f"-D{ENGINE_TAG}_CLKS_PER_BIT={ENGINE_PROTOCOL_CLKS_PER_BIT}",
          *ENGINE_FRAME_SIM_SOURCES, ENGINE_FRAME_TESTBENCH]),
        ("verilator-frame",
         [relative(frame_sim_dir / f"V{ENGINE_FRAME_SIM_TOP}")]),
    ]
    for run in ENGINE_SYNTHESIS_RUNS:
        plan.append((f"yosys-ecp5-engine-run{run}", [
            "yosys", "-p",
            yosys_ecp5_script(ENGINE_TOP, ENGINE_FIT_SOURCES,
                              BUILD / f"engine-run{run}.json", ())]))
    for label, seed, design in ENGINE_ROUTE_CONFIGS:
        config = BUILD / f"route-{label}.cfg"
        plan.append((f"nextpnr-ecp5-{label}", [
            "nextpnr-ecp5", "--25k", "--package", "CABGA256", "--speed", "6",
            "--json", relative(BUILD / f"{design}.json"), "--lpf", LPF,
            "--textcfg", relative(config), "--seed", str(seed),
            "--report", relative(BUILD / f"route-{label}.json")]))
        plan.append((f"ecppack-{label}", [
            "ecppack", "--compress", relative(config),
            relative(BUILD / f"route-{label}.bit")]))
    return plan


REQUIRED_COMMANDS = tuple(label for label, _ in command_plan())


def parse_yosys(path: Path, top: str) -> dict:
    design = json.loads(path.read_text(encoding="utf-8"))
    try:
        module = design["modules"][top]
    except KeyError as exc:
        raise GateError(f"{relative(path)} has no top module {top}") from exc
    types = collections.Counter(cell["type"] for cell in module["cells"].values())
    distributed = sorted(
        cell_type for cell_type in types
        if "$mem" in cell_type.lower() or cell_type.startswith("$_RAM"))
    memories = module.get("memories", {})
    return {
        "lut4": types["SB_LUT4"],
        "flip_flops": sum(count for kind, count in types.items()
                          if kind.startswith("SB_DFF")),
        "carry": types["SB_CARRY"],
        "ebr": types["SB_RAM40_4K"],
        "spram": types["SB_SPRAM256KA"],
        "dsp": types["SB_MAC16"],
        "distributed_memory_cells": distributed,
        "unmapped_memories": sorted(memories),
    }


def parse_pnr(path: Path) -> dict:
    report = json.loads(path.read_text(encoding="utf-8"))
    utilization = report["utilization"]
    clocks = report["fmax"]
    achieved = min(clock["achieved"] for clock in clocks.values())
    constrained = min(clock["constraint"] for clock in clocks.values())
    return {
        "lc": utilization["ICESTORM_LC"]["used"],
        "lc_available": utilization["ICESTORM_LC"]["available"],
        "ebr": utilization["ICESTORM_RAM"]["used"],
        "ebr_available": utilization["ICESTORM_RAM"]["available"],
        "spram": utilization["ICESTORM_SPRAM"]["used"],
        "spram_available": utilization["ICESTORM_SPRAM"]["available"],
        "dsp": utilization["ICESTORM_DSP"]["used"],
        "dsp_available": utilization["ICESTORM_DSP"]["available"],
        "global_buffers": utilization["SB_GB"]["used"],
        "io": utilization["SB_IO"]["used"],
        "fmax_mhz": achieved,
        "constraint_mhz": constrained,
    }


def parse_yosys_ecp5(path: Path, top: str) -> dict:
    """synth_ecp5 cell counts.  lutram counts TRELLIS_DPR16X4, distributed
    RAM the memory rule forbids for the arenas and the model footprint."""
    design = json.loads(path.read_text(encoding="utf-8"))
    try:
        module = design["modules"][top]
    except KeyError as exc:
        raise GateError(f"{relative(path)} has no top module {top}") from exc
    types = collections.Counter(cell["type"] for cell in module["cells"].values())
    distributed = sorted(
        cell_type for cell_type in types
        if "$mem" in cell_type.lower() or cell_type.startswith("$_RAM"))
    memories = module.get("memories", {})
    return {
        "lut4": types["LUT4"],
        "ccu2c": types["CCU2C"],
        "pfumx": types["PFUMX"],
        "l6mux21": types["L6MUX21"],
        "flip_flops": types["TRELLIS_FF"],
        "ebr": types["DP16KD"],
        "dsp": types["MULT18X18D"],
        "lutram": types["TRELLIS_DPR16X4"],
        "distributed_memory_cells": distributed,
        "unmapped_memories": sorted(memories),
    }


def parse_pnr_ecp5(path: Path) -> dict:
    """nextpnr-ecp5's report: packed TRELLIS_COMB/TRELLIS_FF, the block RAM
    and multiplier tiles, and the clock's achieved Fmax.  A report without a
    constrained clock is refused rather than read as unconstrained."""
    report = json.loads(path.read_text(encoding="utf-8"))
    utilization = report["utilization"]
    clocks = report["fmax"]
    if not clocks:
        raise GateError(f"{relative(path)} reports no constrained clock")
    achieved = min(clock["achieved"] for clock in clocks.values())
    constrained = min(clock["constraint"] for clock in clocks.values())
    return {
        "comb": utilization["TRELLIS_COMB"]["used"],
        "comb_available": utilization["TRELLIS_COMB"]["available"],
        "flip_flops": utilization["TRELLIS_FF"]["used"],
        "flip_flops_available": utilization["TRELLIS_FF"]["available"],
        "ebr": utilization["DP16KD"]["used"],
        "ebr_available": utilization["DP16KD"]["available"],
        "dsp": utilization["MULT18X18D"]["used"],
        "dsp_available": utilization["MULT18X18D"]["available"],
        "lutram": utilization["TRELLIS_RAMW"]["used"],
        "io": utilization["TRELLIS_IO"]["used"],
        "clock_buffers": utilization["DCCA"]["used"],
        "fmax_mhz": achieved,
        "constraint_mhz": constrained,
    }


def parse_smoke(text: str) -> dict:
    """Re-derive the compiled smoke results from the log, not from evidence."""
    def named(prefix: str) -> str:
        line = next((entry for entry in text.splitlines()
                     if entry.startswith(prefix)), None)
        if line is None:
            raise GateError(f"compiled smoke log has no {prefix} line")
        return line

    def numbers(line: str) -> dict[str, int]:
        return {key: int(value)
                for key, value in re.findall(r"([a-z_]+)=(\d+)", line)}

    blocks_line = named("F2_BLOCKS=PASS")
    parity_line = named("F2_PARITY=PASS")
    memory_line = named("F2_MEMORY=PASS")
    return {
        "blocks_line": blocks_line,
        "parity_line": parity_line,
        "memory_line": memory_line,
        "latencies": numbers(blocks_line),
        "parity": numbers(parity_line),
        "memory": numbers(memory_line),
    }


def parse_sim(text: str, prefix: str) -> dict:
    """Re-derive one simulation's pass line and its numbers from the log."""
    line = next((entry for entry in text.splitlines()
                 if entry.startswith(prefix)), None)
    if line is None:
        raise GateError(f"simulation log has no {prefix} line")
    return {
        "line": line,
        "numbers": {key: int(value)
                    for key, value in re.findall(r"([a-z_]+)=(\d+)", line)},
    }


def parse_engine_parity(text: str) -> dict:
    """The engine testbench's pass line: counts, and one min-max span per
    engine command class.  The verdict carries the phase tag the vector file
    named, so a stale vector file cannot satisfy a newer arm."""
    line = next((entry for entry in text.splitlines()
                 if entry.startswith(f"{ENGINE_TAG}_PARITY=PASS")), None)
    if line is None:
        raise GateError(
            f"engine simulation log has no {ENGINE_TAG}_PARITY=PASS line")
    counts: dict[str, int] = {}
    spans: dict[str, list[int]] = {}
    for key, value in re.findall(r"([a-z_0-9]+)=(\d+(?:-\d+)?)", line):
        if "-" in value:
            low, high = value.split("-")
            spans[key] = [int(low), int(high)]
        else:
            counts[key] = int(value)
    return {"parity_line": line, "counts": counts, "spans": spans}


def parse_engine_vectors(text: str) -> dict:
    """The producer's report line."""
    line = next((entry for entry in text.splitlines()
                 if entry.startswith(f"{ENGINE_TAG}_VECTORS_WRITTEN")), None)
    if line is None:
        raise GateError(
            f"vector producer log has no {ENGINE_TAG}_VECTORS_WRITTEN line")
    numbers = {key: int(value)
               for key, value in re.findall(r"([a-z_]+)=(\d+)", line)}
    return {"line": line, "count": numbers.get("count", -1),
            "tokens": numbers.get("tokens", -1)}


def parse_pack_check(text: str) -> dict:
    """The producer's packing report: every ternary word it packs from the
    oracle header equals the image's payload word."""
    line = next((entry for entry in text.splitlines()
                 if entry.startswith("PACK_CHECK=PASS")), None)
    if line is None:
        raise GateError("pack-check log has no PACK_CHECK=PASS line")
    numbers = {key: int(value)
               for key, value in re.findall(r"([a-z_]+)=(\d+)", line)}
    return {"line": line, "words": numbers.get("words", -1),
            "image_bytes": numbers.get("image_bytes", -1)}


def parse_protocol_written(text: str) -> dict:
    """The producer's transcript report line: the frames it wrote, the bytes
    they occupy on the wire and the cycles they are estimated to take."""
    line = next((entry for entry in text.splitlines()
                 if entry.startswith(f"{ENGINE_TAG}_PROTOCOL_WRITTEN")), None)
    if line is None:
        raise GateError(
            f"transcript producer log has no {ENGINE_TAG}_PROTOCOL_WRITTEN line")
    numbers = {key: int(value)
               for key, value in re.findall(r"([a-z_]+)=(\d+)", line)}
    return {"line": line,
            "cases": numbers.get("cases", -1),
            "frames": numbers.get("frames", -1),
            "wire_bytes": numbers.get("wire_bytes", -1),
            "est_cycles": numbers.get("est_cycles", -1)}


def parse_protocol_parity(text: str) -> dict:
    """The protocol testbench's pass line: the transcript's counts and the
    min-max spans it measured over the wire.  The verdict carries the phase
    tag, so a stale transcript cannot satisfy a newer arm."""
    line = next((entry for entry in text.splitlines()
                 if entry.startswith(f"{ENGINE_TAG}_PROTOCOL=PASS")), None)
    if line is None:
        raise GateError(
            f"protocol simulation log has no {ENGINE_TAG}_PROTOCOL=PASS line")
    counts: dict[str, int] = {}
    spans: dict[str, list[int]] = {}
    for key, value in re.findall(r"([a-z_0-9]+)=(\d+(?:-\d+)?)", line):
        if "-" in value:
            low, high = value.split("-")
            spans[key] = [int(low), int(high)]
        else:
            counts[key] = int(value)
    return {"protocol_line": line, "counts": counts, "spans": spans}


def parse_frame_parity(text: str) -> dict:
    """The transport testbench's pass line: the cases it ran and the checks
    they made.  The verdict carries the phase tag for the same reason the
    protocol verdict does, and a run that reported a failure never reaches
    the pins."""
    line = next((entry for entry in text.splitlines()
                 if entry.startswith(f"{ENGINE_TAG}_FRAME=PASS")), None)
    if line is None:
        raise GateError(
            f"frame simulation log has no {ENGINE_TAG}_FRAME=PASS line")
    counts: dict[str, int] = {}
    spans: dict[str, list[int]] = {}
    for key, value in re.findall(r"([a-z_0-9]+)=(\d+(?:-\d+)?)", line):
        if "-" in value:
            low, high = value.split("-")
            spans[key] = [int(low), int(high)]
        else:
            counts[key] = int(value)
    if counts.get("fails") != 0:
        raise GateError(
            f"the {ENGINE_TAG} frame simulation reported "
            f"{counts.get('fails')} failures")
    return {"frame_line": line, "counts": counts, "spans": spans}


def required_input_paths() -> list[str]:
    """Every input of both arms, one table: an ECP5-only file is pinned like
    any other, and changing it moves the pins of both arms."""
    return sorted(set(
        FULL_SOURCES + SIM_SOURCES + ECP5_PROBE_SOURCES + ENGINE_FIT_SOURCES
        + ENGINE_SIM_SOURCES + ENGINE_LINT_TOP_SOURCES
        + ENGINE_PROTOCOL_SIM_SOURCES + ENGINE_FRAME_SIM_SOURCES
        + [ENGINE_TESTBENCH, ENGINE_VECTORS_SOURCE, ENGINE_PROTOCOL_TESTBENCH,
           ENGINE_FRAME_TESTBENCH]
        + [
            TESTBENCH, PCF, LPF, SPRAM_MODEL,
            "ports/fpga/image_identity.json", SELF,
            "include/fp_math.h",
        ] + list(MODEL_END.values()) + [UART_RX_SIM_TOP, PACK_MODEL_SOURCE,
                                        IMAGE_HEX_TOOL] + PACK_MODEL_HEADERS
        + [testbench for _, _, testbench, _, _ in MODEL_END_SIMS.values()]))


def required_output_paths() -> list[str]:
    """Artifacts the producer must have left behind, named here rather than
    taken from the evidence, so evidence that lists no artifacts cannot pass."""
    if ARM == "ecp5":
        return required_ecp5_output_paths()
    if ARM == ENGINE_ARM:
        return required_engine_output_paths()
    paths = [relative(BUILD / "include/bitgpt_image_identity.vh")]
    paths += [relative(BUILD / f"{label}.log") for label in REQUIRED_COMMANDS]
    paths += [relative(BUILD / f"block-{name}.json") for name in BLOCKS]
    paths += [relative(BUILD / f"full-run{run}.json") for run in (1, 2)]
    for label in ROUTE_LABELS:
        paths += [relative(BUILD / f"route-{label}.{suffix}")
                  for suffix in ("asc", "json", "bin")]
    paths.append(relative(BUILD / f"sim/V{SIM_TOP}"))
    paths += [relative(BUILD / name) for name in (
        "pack_model", "image/model_image.bin", "image/canonical.bin",
        "image/canonical_betas.bin", "rom/model_image.hex")]
    paths += [relative(BUILD / f"sim-{name}" / Path(testbench).stem)
              for name, (_, _, testbench, _, _) in MODEL_END_SIMS.items()]
    paths += [relative(BUILD / f"block-{name}.json") for name in MODEL_END_BLOCKS]
    paths += [relative(BUILD / f"model-end-run{run}.json") for run in (1, 2)]
    for label in MODEL_END_ROUTE_LABELS:
        paths += [relative(BUILD / f"route-model-end-{label}.{suffix}")
                  for suffix in ("asc", "json", "bin")]
    return sorted(paths)


def required_ecp5_output_paths() -> list[str]:
    paths = [relative(BUILD / "include/bitgpt_image_identity.vh")]
    paths += [relative(BUILD / f"{label}.log") for label, _ in ecp5_plan()]
    paths.append(relative(BUILD / f"sim/V{SIM_TOP}"))
    paths += [relative(BUILD / name) for name in (
        "pack_model", "image/model_image.bin", "image/canonical.bin",
        "image/canonical_betas.bin", "rom/model_image.hex")]
    for design, runs in ECP5_SYNTHESIS_RUNS.items():
        paths += [relative(BUILD / f"{design}-run{run}.json") for run in runs]
    for label in ECP5_ROUTE_LABELS:
        paths += [relative(BUILD / f"route-{label}.{suffix}")
                  for suffix in ("cfg", "json", "bit")]
    return sorted(paths)


def required_engine_output_paths() -> list[str]:
    paths = [relative(BUILD / "include/bitgpt_image_identity.vh"),
             relative(BUILD / "include/bitgpt_protocol_ids.vh")]
    paths += [relative(BUILD / f"{label}.log") for label, _ in engine_plan()]
    paths += [relative(BUILD / name) for name in (
        "fpga_vectors", ENGINE_VECTORS, f"sim/V{ENGINE_SIM_TOP}",
        ENGINE_PROTOCOL_VECTORS, f"sim-protocol/V{ENGINE_PROTOCOL_SIM_TOP}",
        f"sim-frame/V{ENGINE_FRAME_SIM_TOP}",
        "pack_model", "image/model_image.bin", "image/canonical.bin",
        "image/canonical_betas.bin", "rom/model_image.hex")]
    paths += [relative(BUILD / f"engine-run{run}.json")
              for run in ENGINE_SYNTHESIS_RUNS]
    for label in ENGINE_ROUTE_LABELS:
        paths += [relative(BUILD / f"route-{label}.{suffix}")
                  for suffix in ("cfg", "json", "bit")]
    return sorted(paths)


def artifact_hashes() -> dict[str, str]:
    """Every file below the build directory except the evidence itself."""
    outputs = {}
    for path in sorted(BUILD.rglob("*")):
        if path.is_file() and path != EVIDENCE:
            outputs[relative(path)] = sha256(path)
    missing = [path for path in required_output_paths() if path not in outputs]
    if missing:
        raise GateError(f"build directory has no {missing[0]}")
    return outputs


def gate_block() -> dict:
    return {
        "max_fit_lc": MAX_FIT_LC,
        "expected_lc": EXPECTED_LC,
        "expected_ebr": EXPECTED_EBR,
        "expected_spram": EXPECTED_SPRAM,
        "expected_dsp": EXPECTED_DSP,
        "expected_model_end_lc": EXPECTED_MODEL_END["routes"]["seed1"]["lc"],
        # The two probes are separate netlists; this sum is arithmetic only.
        "arithmetic_composite_lc":
            EXPECTED_LC + EXPECTED_MODEL_END["routes"]["seed1"]["lc"],
        "passed": True,
    }


def ecp5_gate_block() -> dict:
    probe = EXPECTED_ECP5["routes"]["probe-seed1-a"]
    return {
        "device": ECP5_DEVICE,
        "constraint_mhz": ECP5_CONSTRAINT_MHZ,
        "footprint_words": EXPECTED_ECP5["memory"]["words"],
        "expected_probe_comb": probe["comb"],
        "expected_probe_flip_flops": probe["flip_flops"],
        "expected_probe_ebr": probe["ebr"],
        "expected_probe_dsp": probe["dsp"],
        # nextpnr-ecp5 packed counts; not an iCE40 LC and not a fit claim.
        "comparable_to_ice40_lc": False,
        "passed": True,
    }


def validate_ecp5(derived: dict) -> None:
    smoke = derived["smoke"]
    # The lane is the same RTL on both parts, so its latencies and its parity
    # against the oracle header are the iCE40 arm's pins, not new ones.
    expect("ECP5 smoke latency fields", set(smoke["latencies"]),
           set(EXPECTED_LATENCIES))
    for name, cycles in EXPECTED_LATENCIES.items():
        expect(f"ECP5 {name} latency", smoke["latencies"][name], cycles)
    for name, value in EXPECTED_PARITY.items():
        if name not in smoke["parity"]:
            raise GateError(f"ECP5 smoke reported no parity field {name}")
        expect(f"ECP5 parity {name}", smoke["parity"][name], value)
    expect("ECP5 smoke memory fields", set(smoke["memory"]),
           set(EXPECTED_ECP5["memory"]))
    for name, value in EXPECTED_ECP5["memory"].items():
        expect(f"ECP5 memory {name}", smoke["memory"][name], value)
    if smoke["memory"]["words"] >= 16384 or not smoke["memory"]["fault_cases"]:
        raise GateError("the ECP5 smoke did not drive the footprint-sized adapter")
    expect("ECP5 gate image sha256", derived["image_sha256"],
           EXPECTED_IDENTITY["image_sha256"])

    expect("ECP5 synthesis set", sorted(derived["synthesis"]), sorted(ECP5_DESIGNS))
    for design, resources in derived["synthesis"].items():
        if resources["distributed_memory_cells"] or resources["unmapped_memories"] \
                or resources["lutram"]:
            raise GateError(f"ECP5 {design} retained distributed or unmapped memory")
        for key, value in EXPECTED_ECP5["synthesis"][design].items():
            expect_tool(f"ECP5 {design} synthesis {key}", resources[key], value)

    expect("ECP5 route set", sorted(derived["routes"]), sorted(ECP5_ROUTE_LABELS))
    for label, route in derived["routes"].items():
        pins = EXPECTED_ECP5["routes"][label]
        for key in ("comb", "flip_flops", "ebr", "dsp", "lutram", "io",
                    "clock_buffers"):
            asserted = expect if key in ECP5_DESIGN_ROUTE_KEYS else expect_tool
            asserted(f"ECP5 route {label} {key}", route[key], pins[key])
        for key, available in ECP5_PART.items():
            expect(f"ECP5 route {label} {key} available",
                   route[f"{key}_available"], available)
        if abs(route["constraint_mhz"] - ECP5_CONSTRAINT_MHZ) > 1e-3:
            raise GateError(f"ECP5 route {label} was constrained to "
                            f"{route['constraint_mhz']} MHz, not {ECP5_CONSTRAINT_MHZ}")
        if route["fmax_mhz"] + 1e-6 < ECP5_CONSTRAINT_MHZ:
            raise GateError(f"ECP5 route {label} Fmax {route['fmax_mhz']:.3f} MHz "
                            f"misses {ECP5_CONSTRAINT_MHZ} MHz")
        expect_tool(f"ECP5 route {label} published Fmax",
                    round(route["fmax_mhz"], 2), pins["fmax_mhz"])

    bitstreams = derived["bitstreams"]
    expect("ECP5 bitstream set", sorted(bitstreams), sorted(ECP5_ROUTE_LABELS))
    if bitstreams["probe-seed1-a"] != bitstreams["probe-seed1-b"]:
        raise GateError(
            "same-machine clean ECP5 builds with the same seed differ in bitstream")
    for label, digest in bitstreams.items():
        expect_tool(f"ECP5 bitstream {label} sha256", digest,
                    EXPECTED_ECP5["bitstream_sha256"][label])


def derive_ecp5() -> dict:
    """Everything the ECP5 arm publishes, re-parsed from its artifacts."""
    synthesis = {}
    for design, (top, _, _) in ECP5_DESIGNS.items():
        runs = ECP5_SYNTHESIS_RUNS[design]
        first = parse_yosys_ecp5(BUILD / f"{design}-run{runs[0]}.json", top)
        for run in runs[1:]:
            if parse_yosys_ecp5(BUILD / f"{design}-run{run}.json", top) != first:
                raise GateError(f"the recorded ECP5 {design} synthesis runs disagree")
            if sha256(BUILD / f"{design}-run{runs[0]}.json") != \
                    sha256(BUILD / f"{design}-run{run}.json"):
                raise GateError(
                    f"two clean ECP5 {design} synthesis runs produced different JSON")
        synthesis[design] = first
    return {
        "smoke": parse_smoke(
            (BUILD / "verilator-smoke.log").read_text(encoding="utf-8")),
        "image_sha256": sha256(BUILD / "image/model_image.bin"),
        "synthesis": synthesis,
        "routes": {label: parse_pnr_ecp5(BUILD / f"route-{label}.json")
                   for label in ECP5_ROUTE_LABELS},
        "bitstreams": {label: sha256(BUILD / f"route-{label}.bit")
                       for label in ECP5_ROUTE_LABELS},
    }


def engine_gate_block() -> dict:
    engine = EXPECTED_ENGINE["routes"]["seed1-a"]
    return {
        "phase": ENGINE_TAG,
        "device": ECP5_DEVICE,
        "constraint_mhz": ECP5_CONSTRAINT_MHZ,
        "footprint_words": EXPECTED_ECP5["memory"]["words"],
        "ternary_words": ENGINE_TERNARY_WORDS,
        "expected_vectors": EXPECTED_ENGINE["parity"]["vectors"],
        "expected_protocol_cases": EXPECTED_ENGINE["protocol"]["cases"],
        "expected_protocol_frames": EXPECTED_ENGINE["protocol"]["frames"],
        "protocol_clks_per_bit": ENGINE_PROTOCOL_CLKS_PER_BIT,
        "build_id": EXPECTED_BUILD_ID,
        "expected_engine_comb": engine["comb"],
        "expected_engine_flip_flops": engine["flip_flops"],
        "expected_engine_ebr": engine["ebr"],
        "expected_engine_dsp": engine["dsp"],
        # nextpnr-ecp5 packed counts; not an iCE40 LC and not a fit claim for
        # the profile.  Parity is simulation against the oracle header, not
        # silicon.
        "comparable_to_ice40_lc": False,
        "physical_validation": False,
        "passed": True,
    }


def validate_engine(derived: dict) -> None:
    tag = ENGINE_TAG
    vectors = derived["vectors"]
    expect(f"{tag} vector count", vectors["count"],
           EXPECTED_ENGINE["vectors"]["count"])
    expect(f"{tag} lockstep tokens", vectors["tokens"],
           EXPECTED_ENGINE["vectors"]["tokens"])
    expect(f"{tag} vector file sha256", derived["vectors_sha256"],
           EXPECTED_ENGINE["vectors_sha256"])
    header = derived["vectors_header"]
    if not header.startswith(f"{tag}_VECTORS count={vectors['count']} "):
        raise GateError(f"the vector file does not name {tag} and its count")
    pack = derived["pack_check"]
    expect(f"{tag} pack-check ternary words", pack["words"], ENGINE_TERNARY_WORDS)
    expect(f"{tag} pack-check image bytes", pack["image_bytes"],
           EXPECTED_IDENTITY["image_bytes"])
    expect(f"{tag} gate image sha256", derived["image_sha256"],
           EXPECTED_IDENTITY["image_sha256"])
    smoke = derived["smoke"]
    expect(f"{tag} parity fields", set(smoke["counts"]),
           set(EXPECTED_ENGINE["parity"]))
    for name, value in EXPECTED_ENGINE["parity"].items():
        expect(f"{tag} parity {name}", smoke["counts"][name], value)
    if smoke["counts"]["vectors"] != vectors["count"]:
        raise GateError(
            f"the {tag} simulation did not consume the produced vectors")
    if not smoke["counts"]["faults"] or not smoke["counts"]["degenerate"]:
        raise GateError(f"the {tag} vectors exercised no fault or degenerate case")
    for kind in ("lane", "round", "ln", "quant", "matvec", "attn", "token", "run"):
        if not smoke["counts"].get(kind):
            raise GateError(f"the {tag} vectors exercised no {kind} command")
    expect(f"{tag} latency span set", set(smoke["spans"]),
           set(EXPECTED_ENGINE["spans"]))
    for name, span in EXPECTED_ENGINE["spans"].items():
        expect(f"{tag} {name} latency span", smoke["spans"][name], span)

    # The transport layer under the protocol, tested on its own: the counts
    # are pinned exactly, so a case that stops running is a refusal and not a
    # quieter pass.  parse_frame_parity has already refused a reported
    # failure; fails stays out of the pins and inside the field set.
    frame = derived["frame"]
    expect(f"{tag} frame fields", set(frame["counts"]),
           set(EXPECTED_ENGINE["frame"]) | {"fails"})
    for name, value in EXPECTED_ENGINE["frame"].items():
        expect(f"{tag} frame {name}", frame["counts"][name], value)
    if frame["spans"]:
        raise GateError(f"the {tag} frame verdict carries an unpinned span")

    # The protocol arm.  The transcript is the producer's, derived from
    # PROTOCOL.md and the packed image; the device answered every frame of it.
    expect(f"{tag} build id", derived["build_id"], EXPECTED_BUILD_ID)
    written = derived["protocol_written"]
    for key, value in EXPECTED_ENGINE["protocol_written"].items():
        expect(f"{tag} transcript {key}", written[key], value)
    expect(f"{tag} transcript sha256", derived["protocol_vectors_sha256"],
           EXPECTED_ENGINE["protocol_vectors_sha256"])
    protocol = derived["protocol"]
    expect(f"{tag} protocol fields", set(protocol["counts"]),
           set(EXPECTED_ENGINE["protocol"]))
    for name, value in EXPECTED_ENGINE["protocol"].items():
        expect(f"{tag} protocol {name}", protocol["counts"][name], value)
    expect(f"{tag} protocol span set", set(protocol["spans"]),
           set(EXPECTED_ENGINE["protocol_spans"]))
    for name, span in EXPECTED_ENGINE["protocol_spans"].items():
        expect(f"{tag} protocol {name} span", protocol["spans"][name], span)
    if protocol["counts"]["fails"]:
        raise GateError(f"the {tag} protocol simulation reported a failure")
    for name in ("cases", "frames"):
        if protocol["counts"][name] != written[name]:
            raise GateError(
                f"the {tag} protocol simulation consumed "
                f"{protocol['counts'][name]} {name}, the producer wrote "
                f"{written[name]}")
    for kind in ("errors", "discards", "runs", "replays", "aborts",
                 "token_checks"):
        if not protocol["counts"].get(kind):
            raise GateError(f"the {tag} transcript exercised no {kind} case")
    handshake_k = protocol["counts"]["handshake_k"]
    if handshake_k >= 10 * ENGINE_PROTOCOL_CLKS_PER_BIT:
        raise GateError(
            f"the {tag} device's handshake slack is {handshake_k} cycles, a "
            f"whole wire byte at the pinned divisor; it must be a fixed, "
            f"small pipeline delay")
    header = derived["protocol_header"]
    prefix = (f"{tag}_PROTOCOL_VECTORS cases={protocol['counts']['cases']} "
              f"frames={protocol['counts']['frames']} ")
    if not header.startswith(prefix):
        raise GateError(
            f"the transcript does not name {tag} and its case and frame counts")
    for field in (f"image_sha256={EXPECTED_IDENTITY['image_sha256']}",
                  f"image_bytes={EXPECTED_IDENTITY['image_bytes']}",
                  f"divisor={ENGINE_PROTOCOL_CLKS_PER_BIT}",
                  f"build_id={EXPECTED_BUILD_ID}"):
        if f" {field}" not in header:
            raise GateError(f"the transcript header does not carry {field}")
    # The device runs the same engine the parity vectors measured: a whole
    # run_op of width W must take the engine's own span for that width, offset
    # by the fixed handshake delay and nothing else.
    for width in (8, 16, 64):
        low, high = EXPECTED_ENGINE["spans"][f"run_n{width}"]
        wire = protocol["spans"][f"run_w{width}"]
        if wire[0] < low + handshake_k or wire[1] > high + handshake_k:
            raise GateError(
                f"the {tag} protocol run_w{width} span {wire[0]}-{wire[1]} is "
                f"not the engine's run_n{width} span {low}-{high} offset by "
                f"the handshake delay {handshake_k}")

    expect(f"{tag} synthesis set", sorted(derived["synthesis"]), ["engine"])
    for design, resources in derived["synthesis"].items():
        if resources["distributed_memory_cells"] or resources["unmapped_memories"] \
                or resources["lutram"]:
            raise GateError(
                f"{tag} {design} retained distributed or unmapped memory")
        for key, value in EXPECTED_ENGINE["synthesis"][design].items():
            expect_tool(f"{tag} {design} synthesis {key}", resources[key], value)

    expect(f"{tag} route set", sorted(derived["routes"]),
           sorted(ENGINE_ROUTE_LABELS))
    for label, route in derived["routes"].items():
        pins = EXPECTED_ENGINE["routes"][label]
        for key in ("comb", "flip_flops", "ebr", "dsp", "lutram", "io",
                    "clock_buffers"):
            asserted = expect if key in ECP5_DESIGN_ROUTE_KEYS else expect_tool
            asserted(f"{tag} route {label} {key}", route[key], pins[key])
        for key, available in ECP5_PART.items():
            expect(f"{tag} route {label} {key} available",
                   route[f"{key}_available"], available)
        if abs(route["constraint_mhz"] - ECP5_CONSTRAINT_MHZ) > 1e-3:
            raise GateError(f"{tag} route {label} was constrained to "
                            f"{route['constraint_mhz']} MHz, not {ECP5_CONSTRAINT_MHZ}")
        if route["fmax_mhz"] + 1e-6 < ECP5_CONSTRAINT_MHZ:
            raise GateError(f"{tag} route {label} Fmax {route['fmax_mhz']:.3f} MHz "
                            f"misses {ECP5_CONSTRAINT_MHZ} MHz")
        expect_tool(f"{tag} route {label} published Fmax",
                    round(route["fmax_mhz"], 2), pins["fmax_mhz"])

    bitstreams = derived["bitstreams"]
    expect(f"{tag} bitstream set", sorted(bitstreams), sorted(ENGINE_ROUTE_LABELS))
    if bitstreams["seed1-a"] != bitstreams["seed1-b"]:
        raise GateError(f"same-machine clean {tag} builds with the same seed "
                        "differ in bitstream")
    for label, digest in bitstreams.items():
        expect_tool(f"{tag} bitstream {label} sha256", digest,
                    EXPECTED_ENGINE["bitstream_sha256"][label])


def derive_engine() -> dict:
    """Everything the engine arm publishes, re-parsed from its artifacts."""
    runs = ENGINE_SYNTHESIS_RUNS
    first = parse_yosys_ecp5(BUILD / f"engine-run{runs[0]}.json", ENGINE_TOP)
    for run in runs[1:]:
        if parse_yosys_ecp5(BUILD / f"engine-run{run}.json", ENGINE_TOP) != first:
            raise GateError(
                f"the recorded {ENGINE_TAG} engine synthesis runs disagree")
        if sha256(BUILD / f"engine-run{runs[0]}.json") != \
                sha256(BUILD / f"engine-run{run}.json"):
            raise GateError(f"two clean {ENGINE_TAG} engine synthesis runs "
                            "produced different JSON")
    with (BUILD / ENGINE_VECTORS).open(encoding="utf-8") as handle:
        vectors_header = handle.readline().rstrip("\n")
    with (BUILD / ENGINE_PROTOCOL_VECTORS).open(encoding="utf-8") as handle:
        protocol_header = handle.readline().rstrip("\n")
    return {
        "build_id": protocol_build_id(),
        "protocol_written": parse_protocol_written(
            (BUILD / "fpga-vectors-protocol.log").read_text(encoding="utf-8")),
        "protocol_header": protocol_header,
        "protocol_vectors_sha256": sha256(BUILD / ENGINE_PROTOCOL_VECTORS),
        "protocol": parse_protocol_parity(
            (BUILD / "verilator-protocol.log").read_text(encoding="utf-8")),
        "frame": parse_frame_parity(
            (BUILD / "verilator-frame.log").read_text(encoding="utf-8")),
        "vectors": parse_engine_vectors(
            (BUILD / "fpga-vectors.log").read_text(encoding="utf-8")),
        "vectors_header": vectors_header,
        "vectors_sha256": sha256(BUILD / ENGINE_VECTORS),
        "pack_check": parse_pack_check(
            (BUILD / "pack-check.log").read_text(encoding="utf-8")),
        "image_sha256": sha256(BUILD / "image/model_image.bin"),
        "smoke": parse_engine_parity(
            (BUILD / "verilator-smoke.log").read_text(encoding="utf-8")),
        "synthesis": {"engine": first},
        "routes": {label: parse_pnr_ecp5(BUILD / f"route-{label}.json")
                   for label in ENGINE_ROUTE_LABELS},
        "bitstreams": {label: sha256(BUILD / f"route-{label}.bit")
                       for label in ENGINE_ROUTE_LABELS},
    }


def validate_resources(synthesis: dict, routes: dict[str, dict],
                       bitstreams: dict[str, str]) -> None:
    expect_tool("full synthesis LUT4", synthesis["lut4"], EXPECTED_LUT4)
    expect_tool("full synthesis flip-flops", synthesis["flip_flops"],
                EXPECTED_FLIP_FLOPS)
    expect_tool("full synthesis carry", synthesis["carry"], EXPECTED_CARRY)
    expect_tool("full synthesis EBR", synthesis["ebr"], EXPECTED_EBR)
    expect_tool("full synthesis SPRAM", synthesis["spram"], EXPECTED_SPRAM)
    expect_tool("full synthesis DSP", synthesis["dsp"], EXPECTED_DSP)
    if synthesis["distributed_memory_cells"] or synthesis["unmapped_memories"]:
        raise GateError("full synthesis retained distributed or unmapped memory")

    if set(routes) != set(ROUTE_LABELS):
        raise GateError(f"routes are {sorted(routes)}, "
                        f"expected {sorted(ROUTE_LABELS)}")
    for label in ROUTE_LABELS:
        route = routes[label]
        if route["lc"] > MAX_FIT_LC:
            raise GateError(f"route {label} used {route['lc']} LC, the probe "
                            f"ceiling permits at most {MAX_FIT_LC}")
        expect_tool(f"route {label} LC", route["lc"], EXPECTED_LC)
        expect(f"route {label} LC available", route["lc_available"], PART_LC)
        expect_tool(f"route {label} EBR", route["ebr"], EXPECTED_EBR)
        expect(f"route {label} EBR available", route["ebr_available"], PART_EBR)
        expect_tool(f"route {label} SPRAM", route["spram"], EXPECTED_SPRAM)
        expect(f"route {label} SPRAM available", route["spram_available"],
               PART_SPRAM)
        expect_tool(f"route {label} DSP", route["dsp"], EXPECTED_DSP)
        expect(f"route {label} DSP available", route["dsp_available"], PART_DSP)
        expect_tool(f"route {label} global buffers", route["global_buffers"],
                    EXPECTED_GLOBAL_BUFFERS)
        expect(f"route {label} IO", route["io"], EXPECTED_IO)
        # nextpnr reports the constraint as a single-precision period
        # converted back to MHz, so 12 MHz reads as 12.00004768.
        if abs(route["constraint_mhz"] - CONSTRAINT_MHZ) > 1e-3:
            raise GateError(f"route {label} was constrained to "
                            f"{route['constraint_mhz']} MHz, not {CONSTRAINT_MHZ}")
        if route["fmax_mhz"] + 1e-6 < CONSTRAINT_MHZ:
            raise GateError(f"route {label} Fmax {route['fmax_mhz']:.3f} MHz "
                            f"misses {CONSTRAINT_MHZ} MHz")
        expect_tool(f"route {label} published Fmax",
                    round(route["fmax_mhz"], 2), PUBLISHED_FMAX_MHZ[label])

    if set(bitstreams) != set(ROUTE_LABELS):
        raise GateError(f"bitstreams are {sorted(bitstreams)}, "
                        f"expected {sorted(ROUTE_LABELS)}")
    if bitstreams["seed1-a"] != bitstreams["seed1-b"]:
        raise GateError(
            "same-machine clean builds with the same seed differ in bitstream")
    for label in ROUTE_LABELS:
        expect_tool(f"bitstream {label} sha256", bitstreams[label],
                    EXPECTED_BITSTREAM_SHA256[label])


def validate_blocks(blocks: dict[str, dict], synthesis: dict) -> None:
    expect("synthesised block set", sorted(blocks), sorted(BLOCKS))
    for name, resources in blocks.items():
        if resources["distributed_memory_cells"] or resources["unmapped_memories"]:
            raise GateError(f"{name} retained distributed or unmapped memory")
        for key, count in EXPECTED_BLOCK_RESOURCES[name].items():
            expect_tool(f"block {name} {key}", resources[key], count)
    expect_tool("mapped arena EBRs (full probe minus lane)",
                synthesis["ebr"] - blocks["fixed_math_lane"]["ebr"],
                EXPECTED_ARENA_EBR)


def validate_smoke(smoke: dict) -> None:
    expect("smoke latency fields", set(smoke["latencies"]),
           set(EXPECTED_LATENCIES))
    for name, cycles in EXPECTED_LATENCIES.items():
        expect(f"{name} latency", smoke["latencies"][name], cycles)
    for name, value in EXPECTED_PARITY.items():
        if name not in smoke["parity"]:
            raise GateError(f"compiled smoke reported no parity field {name}")
        expect(f"parity {name}", smoke["parity"][name], value)
    expect("smoke memory fields", set(smoke["memory"]), set(EXPECTED_MEMORY))
    for name, value in EXPECTED_MEMORY.items():
        expect(f"memory {name}", smoke["memory"][name], value)


def validate_model_end(arm: dict, probe_lc: int) -> None:
    """probe_lc is the F2 probe's own routed LC, already validated above: the
    pinned number on the pinned toolchain, this run's number on any other."""
    expect("gate image sha256", arm["image_sha256"],
           EXPECTED_IDENTITY["image_sha256"])
    expect("MODEL_END simulation set", sorted(arm["sims"]),
           sorted(EXPECTED_MODEL_END_SIMS))
    for name, (prefix, pins) in EXPECTED_MODEL_END_SIMS.items():
        sim = arm["sims"][name]
        if not sim["line"].startswith(prefix):
            raise GateError(f"{name} simulation did not print {prefix}")
        for key, value in pins.items():
            if key not in sim["numbers"]:
                raise GateError(f"{name} simulation reported no field {key}")
            expect(f"{name} simulation {key}", sim["numbers"][key], value)
    synthesis = arm["synthesis"]
    if synthesis["distributed_memory_cells"] or synthesis["unmapped_memories"]:
        raise GateError("MODEL_END synthesis retained distributed or unmapped memory")
    for key, value in EXPECTED_MODEL_END["synthesis"].items():
        expect_tool(f"MODEL_END synthesis {key}", synthesis[key], value)
    expect("MODEL_END block set", sorted(arm["blocks"]), sorted(MODEL_END_BLOCKS))
    for name, resources in arm["blocks"].items():
        if resources["distributed_memory_cells"] or resources["unmapped_memories"]:
            raise GateError(f"{name} retained distributed or unmapped memory")
        for key, value in EXPECTED_MODEL_END["blocks"][name].items():
            expect_tool(f"MODEL_END block {name} {key}", resources[key], value)
    expect("MODEL_END route set", sorted(arm["routes"]),
           sorted(MODEL_END_ROUTE_LABELS))
    for label, route in arm["routes"].items():
        pins = EXPECTED_MODEL_END["routes"][label]
        for key in ("lc", "ebr", "spram", "dsp", "global_buffers", "io"):
            asserted = expect if key in ICE40_DESIGN_ROUTE_KEYS else expect_tool
            asserted(f"MODEL_END route {label} {key}", route[key], pins[key])
        expect(f"MODEL_END route {label} LC available", route["lc_available"], PART_LC)
        expect(f"MODEL_END route {label} EBR available", route["ebr_available"], PART_EBR)
        if abs(route["constraint_mhz"] - CONSTRAINT_MHZ) > 1e-3:
            raise GateError(f"MODEL_END route {label} was constrained to "
                            f"{route['constraint_mhz']} MHz, not {CONSTRAINT_MHZ}")
        if route["fmax_mhz"] + 1e-6 < CONSTRAINT_MHZ:
            raise GateError(f"MODEL_END route {label} Fmax {route['fmax_mhz']:.3f} "
                            f"MHz misses {CONSTRAINT_MHZ} MHz")
        expect_tool(f"MODEL_END route {label} published Fmax",
                    round(route["fmax_mhz"], 2), pins["fmax_mhz"])
        # Not a fit claim: the probes are separate netlists.  A sum past the
        # part would still be a finding the documents must not paper over, so
        # this threshold holds on every toolchain, against that run's own LC.
        if route["lc"] + probe_lc > PART_LC:
            raise GateError("the two probes' LC sum exceeds the part")
    expect("MODEL_END bitstream set", sorted(arm["bitstreams"]),
           sorted(MODEL_END_ROUTE_LABELS))
    for label, digest in arm["bitstreams"].items():
        expect_tool(f"MODEL_END bitstream {label} sha256", digest,
                    EXPECTED_MODEL_END["bitstream_sha256"][label])


def derive_model_end() -> dict:
    synthesis = parse_yosys(BUILD / "model-end-run1.json", MODEL_END_TOP)
    if parse_yosys(BUILD / "model-end-run2.json", MODEL_END_TOP) != synthesis:
        raise GateError("the two recorded MODEL_END synthesis runs disagree")
    if sha256(BUILD / "model-end-run1.json") != sha256(BUILD / "model-end-run2.json"):
        raise GateError("two clean MODEL_END synthesis runs produced different JSON")
    return {
        "image_sha256": sha256(BUILD / "image/model_image.bin"),
        "sims": {name: parse_sim(
                     (BUILD / f"verilator-{name}-sim.log").read_text(encoding="utf-8"),
                     prefix)
                 for name, (prefix, _) in EXPECTED_MODEL_END_SIMS.items()},
        "synthesis": synthesis,
        "blocks": {name: parse_yosys(BUILD / f"block-{name}.json", top)
                   for name, (top, _) in MODEL_END_BLOCKS.items()},
        "routes": {label: parse_pnr(BUILD / f"route-model-end-{label}.json")
                   for label in MODEL_END_ROUTE_LABELS},
        "bitstreams": {label: sha256(BUILD / f"route-model-end-{label}.bin")
                       for label in MODEL_END_ROUTE_LABELS},
    }


def derive() -> dict:
    """Everything the gate publishes, re-parsed from the artifacts on disk."""
    synthesis = parse_yosys(BUILD / "full-run1.json", FIT_TOP)
    if parse_yosys(BUILD / "full-run2.json", FIT_TOP) != synthesis:
        raise GateError("the two recorded full synthesis runs disagree")
    if sha256(BUILD / "full-run1.json") != sha256(BUILD / "full-run2.json"):
        raise GateError("two clean full synthesis runs produced different JSON")
    return {
        "synthesis": synthesis,
        "blocks": {name: parse_yosys(BUILD / f"block-{name}.json", top)
                   for name, (top, _, _) in BLOCKS.items()},
        "routes": {label: parse_pnr(BUILD / f"route-{label}.json")
                   for label in ROUTE_LABELS},
        "bitstreams": {label: sha256(BUILD / f"route-{label}.bin")
                       for label in ROUTE_LABELS},
        "smoke": parse_smoke(
            (BUILD / "verilator-smoke.log").read_text(encoding="utf-8")),
        "model_end": derive_model_end(),
    }


def validate(derived: dict) -> None:
    validate_smoke(derived["smoke"])
    validate_blocks(derived["blocks"], derived["synthesis"])
    validate_resources(derived["synthesis"], derived["routes"],
                       derived["bitstreams"])
    validate_model_end(derived["model_end"], derived["routes"]["seed1-a"]["lc"])


def start_build() -> tuple[str, dict, dict]:
    """Common producer preamble: the code's pins against the tree, a fresh
    build directory, the identity include (and, for the engine arm, the
    device's build-id include beside it), the arm's live tools, and the pin
    policy those tools put the run under.

    This is the only place an unpinned toolchain is tolerated, and only when
    UNPINNED_TOOLS_ENV asks for it (see live_tools).  The policy turns on for
    an actual version mismatch that was waived, never for the variable alone,
    so a run on the pinned toolchain enforces every pin it always did."""
    before_status = git("status", "--porcelain=v1", "--untracked-files=all")
    verify_pinned_inputs()
    if BUILD.exists():
        shutil.rmtree(BUILD)
    BUILD.mkdir(parents=True)
    identity = identity_header()
    if ARM == ENGINE_ARM:
        protocol_ids_header()
    (BUILD / "image").mkdir()
    (BUILD / "rom").mkdir()
    tools = live_tools(allow_unpinned=unpinned_tools_allowed())
    set_pin_policy(bool(unpinned_versions(tools)))
    return before_status, identity, tools


def record_unpinned(evidence: dict, tools: dict[str, dict[str, str]]) -> None:
    """Say in the record itself that this run waived a version pin.

    The marker, the versions that were waived and every number the run
    reported instead of asserting go in together, so a reader and the
    asserters can see exactly which pins were not enforced and what this
    toolchain produced against each of them.  A pinned run adds nothing: its
    evidence is byte for byte the file it has always been."""
    if not PINS.unpinned:
        return
    evidence["tools_unpinned"] = True
    evidence["unpinned_tools"] = {name: tools[name]["version"]
                                  for name in unpinned_versions(tools)}
    evidence["unpinned_reported"] = PINS.reported


def finish_build(before_status: str, commands: list[dict],
                 plan: list[tuple[str, list[str]]]) -> tuple[str, dict, dict]:
    """Common producer epilogue: the tree is as it was, every input and every
    artifact is hashed, and the commands run were the plan's, in order."""
    after_status = git("status", "--porcelain=v1", "--untracked-files=all")
    if before_status != after_status:
        raise GateError("producer changed tracked/unignored worktree state")
    inputs = {path: sha256(ROOT / path) for path in required_input_paths()}
    outputs = artifact_hashes()
    recorded_commands = tuple(record["label"] for record in commands)
    if recorded_commands != tuple(label for label, _ in plan):
        raise GateError(f"command sequence is {recorded_commands}")
    return after_status, inputs, outputs


def evidence_common(schema: str, identity: dict, tools: dict, after_status: str,
                    commands: list[dict], inputs: dict, outputs: dict) -> dict:
    return {
        "schema": schema,
        "created_utc": datetime.now(timezone.utc).isoformat(),
        "source_commit": git("rev-parse", "HEAD"),
        "git_status_at_build": after_status,
        "donor_commit": DONOR_COMMIT,
        "direct_donor_hashes": DIRECT_DONOR_HASHES,
        "fork_hashes": FORK_HASHES,
        "image_identity": {
            "image_bytes": identity["image_bytes"],
            "image_sha256": identity["image_sha256"],
            "fingerprint": identity["fingerprint"],
        },
        "tools": tools,
        "platform": platform.platform(),
        "commands": commands,
        "inputs": inputs,
        "outputs": outputs,
    }


def write_evidence(evidence: dict) -> None:
    EVIDENCE.write_text(
        json.dumps(evidence, indent=2, sort_keys=True) + "\n",
        encoding="utf-8")


def build() -> None:
    before_status, identity, tools = start_build()
    plan = command_plan()
    commands: list[dict] = []
    for label, argv in plan:
        run_command(label, argv, commands)

    derived = derive()
    validate(derived)
    after_status, inputs, outputs = finish_build(before_status, commands, plan)

    smoke = derived["smoke"]
    evidence = evidence_common(SCHEMA, identity, tools, after_status, commands,
                               inputs, outputs)
    evidence.update({
        "smoke_line": smoke["blocks_line"],
        "parity_line": smoke["parity_line"],
        "memory_line": smoke["memory_line"],
        "latencies_cycles": smoke["latencies"],
        "parity": smoke["parity"],
        "memory": smoke["memory"],
        "block_synthesis": derived["blocks"],
        "full_synthesis": derived["synthesis"],
        "routes": derived["routes"],
        "bitstream_sha256": derived["bitstreams"],
        "model_end": derived["model_end"],
        "gate": gate_block(),
    })
    record_unpinned(evidence, tools)
    write_evidence(evidence)
    primary = derived["routes"]["seed1-a"]
    print(
        "F2_BUILD=PASS "
        f"lc={primary['lc']}/{primary['lc_available']} "
        f"ebr={primary['ebr']}/{primary['ebr_available']} "
        f"spram={primary['spram']}/{primary['spram_available']} "
        f"dsp={primary['dsp']}/{primary['dsp_available']} "
        f"fmax_seed1={primary['fmax_mhz']:.2f}MHz "
        f"fmax_seed2={derived['routes']['seed2']['fmax_mhz']:.2f}MHz "
        f"parity={smoke['parity']['vectors']} "
        f"model_end_lc={derived['model_end']['routes']['seed1']['lc']} "
        f"model_end_fmax={derived['model_end']['routes']['seed1']['fmax_mhz']:.2f}MHz "
        f"tree={'clean' if not after_status else 'dirty-recorded'}"
        f"{tools_suffix(tools)}")


def build_ecp5() -> None:
    before_status, identity, tools = start_build()
    plan = ecp5_plan()
    commands: list[dict] = []
    for label, argv in plan:
        run_command(label, argv, commands)

    derived = derive_ecp5()
    validate_ecp5(derived)
    after_status, inputs, outputs = finish_build(before_status, commands, plan)

    smoke = derived["smoke"]
    evidence = evidence_common(ECP5_SCHEMA, identity, tools, after_status,
                               commands, inputs, outputs)
    evidence.update({
        "smoke_line": smoke["blocks_line"],
        "parity_line": smoke["parity_line"],
        "memory_line": smoke["memory_line"],
        "latencies_cycles": smoke["latencies"],
        "parity": smoke["parity"],
        "memory": smoke["memory"],
        "image_sha256": derived["image_sha256"],
        "synthesis": derived["synthesis"],
        "routes": derived["routes"],
        "bitstream_sha256": derived["bitstreams"],
        "gate": ecp5_gate_block(),
    })
    record_unpinned(evidence, tools)
    write_evidence(evidence)
    probe = derived["routes"]["probe-seed1-a"]
    routes = derived["routes"]
    print(
        "F2_ECP5_BUILD=PASS "
        f"device={ECP5_DEVICE} "
        f"comb={probe['comb']}/{probe['comb_available']} "
        f"ff={probe['flip_flops']} "
        f"ebr={probe['ebr']}/{probe['ebr_available']} "
        f"dsp={probe['dsp']}/{probe['dsp_available']} "
        f"fmax_seed1={probe['fmax_mhz']:.2f}MHz "
        f"fmax_seed2={routes['probe-seed2']['fmax_mhz']:.2f}MHz "
        f"parity={smoke['parity']['vectors']} "
        f"fault_cases={smoke['memory']['fault_cases']} "
        f"sha256_icepi_comb={routes['sha256-icepi-seed1']['comb']} "
        f"model_end_icepi_comb={routes['model-end-icepi-seed1']['comb']} "
        f"tree={'clean' if not after_status else 'dirty-recorded'}"
        f"{tools_suffix(tools)}")


def build_engine() -> None:
    before_status, identity, tools = start_build()
    plan = engine_plan()
    commands: list[dict] = []
    for label, argv in plan:
        run_command(label, argv, commands)

    derived = derive_engine()
    validate_engine(derived)
    after_status, inputs, outputs = finish_build(before_status, commands, plan)

    smoke = derived["smoke"]
    evidence = evidence_common(ENGINE_SCHEMA, identity, tools, after_status,
                               commands, inputs, outputs)
    evidence.update({
        "phase": ENGINE_TAG,
        "vectors_line": derived["vectors"]["line"],
        "vectors_header": derived["vectors_header"],
        "vectors": {"count": derived["vectors"]["count"],
                    "tokens": derived["vectors"]["tokens"]},
        "vectors_sha256": derived["vectors_sha256"],
        "pack_check_line": derived["pack_check"]["line"],
        "pack_check": {"words": derived["pack_check"]["words"],
                       "image_bytes": derived["pack_check"]["image_bytes"]},
        "image_sha256": derived["image_sha256"],
        "parity_line": smoke["parity_line"],
        "parity": smoke["counts"],
        "latency_spans_cycles": smoke["spans"],
        "frame_line": derived["frame"]["frame_line"],
        "frame": derived["frame"]["counts"],
        "build_id": derived["build_id"],
        "protocol_written_line": derived["protocol_written"]["line"],
        "protocol_written": {
            key: derived["protocol_written"][key]
            for key in ("cases", "frames", "wire_bytes", "est_cycles")},
        "protocol_header": derived["protocol_header"],
        "protocol_vectors_sha256": derived["protocol_vectors_sha256"],
        "protocol_line": derived["protocol"]["protocol_line"],
        "protocol": derived["protocol"]["counts"],
        "protocol_spans_cycles": derived["protocol"]["spans"],
        "synthesis": derived["synthesis"],
        "routes": derived["routes"],
        "bitstream_sha256": derived["bitstreams"],
        "gate": engine_gate_block(),
    })
    record_unpinned(evidence, tools)
    write_evidence(evidence)
    engine = derived["routes"]["seed1-a"]
    counts = smoke["counts"]
    protocol = derived["protocol"]["counts"]
    chunk_ack = derived["protocol"]["spans"]["chunk_ack_latency"]
    print(
        f"{ENGINE_TAG}_BUILD=PASS "
        f"device={ECP5_DEVICE} "
        f"vectors={counts['vectors']} "
        f"pack_check={derived['pack_check']['words']} "
        f"frame_cases={derived['frame']['counts']['cases']} "
        f"protocol_cases={protocol['cases']} "
        f"protocol_frames={protocol['frames']} "
        f"chunk_ack_latency={chunk_ack[0]}-{chunk_ack[1]} "
        f"comb={engine['comb']}/{engine['comb_available']} "
        f"ff={engine['flip_flops']} "
        f"ebr={engine['ebr']}/{engine['ebr_available']} "
        f"dsp={engine['dsp']}/{engine['dsp_available']} "
        f"fmax_seed1={engine['fmax_mhz']:.2f}MHz "
        f"fmax_seed2={derived['routes']['seed2']['fmax_mhz']:.2f}MHz "
        f"tree={'clean' if not after_status else 'dirty-recorded'}"
        f"{tools_suffix(tools)}")


def open_evidence(schema: str) -> tuple[dict, str, dict]:
    """check()'s first two steps, shared by both arms.

    Order matters.  First the code's own pins are checked against the working
    tree and the live toolchain, with nothing taken from the evidence.  Then
    the evidence is bound to this commit and to a clean build.  Evidence that
    names a substitute tool or was re-labelled with a new commit and new input
    hashes fails here, before any number in it is looked at.

    An asserter enforces every pin without exception, so it runs under the
    pinned policy whatever the environment says, and refuses outright a record
    that says it was produced under the other one.
    """
    set_pin_policy(False)
    if not EVIDENCE.is_file():
        raise GateError(f"no evidence at {relative(EVIDENCE)}; run the producer first")
    evidence = json.loads(EVIDENCE.read_text(encoding="utf-8"))
    if evidence.get("schema") != schema:
        raise GateError("unsupported evidence schema")
    refuse_unpinned_record(evidence)
    status = git("status", "--porcelain=v1", "--untracked-files=all")
    if status:
        raise GateError("assertion gate requires a clean worktree")
    head = git("rev-parse", "HEAD")

    # 1. The code's pins against the tree and the live machine.
    verify_pinned_inputs()
    live = verify_tools(evidence.get("tools", {}))

    # 2. Binding of the evidence to this commit and this tree.
    if "git_status_at_build" not in evidence:
        raise GateError("evidence does not record the worktree state at build")
    if evidence["git_status_at_build"]:
        raise GateError("evidence was produced from a dirty worktree")
    if evidence.get("source_commit") != head:
        raise GateError("evidence source commit is not current HEAD")
    expect("recorded input hashes", evidence.get("inputs"),
           {path: sha256(ROOT / path) for path in required_input_paths()})
    return evidence, head, live


def verify_artifacts_and_commands(evidence: dict,
                                  plan: list[tuple[str, list[str]]]) -> dict:
    """check()'s steps 3 and 4: the artifacts are exactly the files on disk,
    hashed, containing the declared set; and the producer ran exactly the
    declared commands with exactly the declared argv, in order, successfully,
    each log still being the log that step wrote."""
    outputs = artifact_hashes()
    expect("recorded artifact set", sorted(evidence.get("outputs", {})),
           sorted(outputs))
    for path, digest in outputs.items():
        if evidence["outputs"][path] != digest:
            raise GateError(f"output changed or missing: {path}")
    commands = evidence.get("commands", [])
    expect("command count", len(commands), len(plan))
    for record, (label, argv) in zip(commands, plan):
        expect("command label", record.get("label"), label)
        expect(f"{label} argv", record.get("argv"), argv)
        expect(f"{label} log path", record.get("log"),
               relative(BUILD / f"{label}.log"))
        if record.get("exit_code") != 0:
            raise GateError(f"recorded command failed: {label}")
        expect(f"{label} log hash", record.get("log_sha256"),
               outputs[record["log"]])
    return outputs


def verify_common_agreement(evidence: dict, live: dict) -> None:
    """The arm-independent part of check()'s last step."""
    expect("donor commit", evidence.get("donor_commit"), DONOR_COMMIT)
    expect("recorded donor hashes", evidence.get("direct_donor_hashes"),
           DIRECT_DONOR_HASHES)
    expect("recorded fork hashes", evidence.get("fork_hashes"), FORK_HASHES)
    expect("recorded image identity", evidence.get("image_identity"),
           EXPECTED_IDENTITY)
    expect("recorded tools", evidence.get("tools"), live)
    if not isinstance(evidence.get("platform"), str) or not evidence["platform"]:
        raise GateError("evidence records no platform")
    created = datetime.fromisoformat(evidence.get("created_utc", ""))
    if created > datetime.now(timezone.utc) + timedelta(minutes=5):
        raise GateError("evidence claims a creation time in the future")


def check() -> None:
    """Assertion-only, and deliberately not a reader of its own evidence.

    The pins are checked first, then the binding, then the artifacts and the
    command record (open_evidence, verify_artifacts_and_commands); every
    published number is re-derived from the artifacts and compared with the
    pins; only after all of that is the evidence required to agree with what
    was just established.  Evidence that asserts a passing number fails at the
    first step it reaches.
    """
    evidence, head, live = open_evidence(SCHEMA)
    verify_artifacts_and_commands(evidence, command_plan())

    # 5. Re-derive rather than believe.
    derived = derive()
    validate(derived)

    # 6. Only now is it meaningful to require the evidence to agree.
    verify_common_agreement(evidence, live)
    expect("recorded full synthesis", evidence.get("full_synthesis"),
           derived["synthesis"])
    expect("recorded block synthesis", evidence.get("block_synthesis"),
           derived["blocks"])
    expect("recorded routes", evidence.get("routes"), derived["routes"])
    expect("recorded bitstream hashes", evidence.get("bitstream_sha256"),
           derived["bitstreams"])
    smoke = derived["smoke"]
    expect("recorded smoke line", evidence.get("smoke_line"),
           smoke["blocks_line"])
    expect("recorded parity line", evidence.get("parity_line"),
           smoke["parity_line"])
    expect("recorded memory line", evidence.get("memory_line"),
           smoke["memory_line"])
    expect("recorded latencies", evidence.get("latencies_cycles"),
           smoke["latencies"])
    expect("recorded parity", evidence.get("parity"), smoke["parity"])
    expect("recorded memory cases", evidence.get("memory"), smoke["memory"])
    expect("recorded MODEL_END arm", evidence.get("model_end"),
           derived["model_end"])
    expect("recorded gate block", evidence.get("gate"), gate_block())

    route = derived["routes"]["seed1-a"]
    arm = derived["model_end"]
    print(
        "F2_GATE=PASS assertion_only=YES "
        f"commit={head[:12]} lc={route['lc']}/{route['lc_available']} "
        f"headroom={route['lc_available'] - route['lc']} "
        f"ebr={route['ebr']}/{route['ebr_available']} "
        f"spram={route['spram']}/{route['spram_available']} "
        f"dsp={route['dsp']}/{route['dsp_available']} "
        f"fmax={route['fmax_mhz']:.2f}MHz "
        f"parity={smoke['parity']['vectors']} "
        f"memory={smoke['memory']['spram_cases'] + smoke['memory']['ebr_cases']} "
        f"model_end_lc={arm['routes']['seed1']['lc']}/{arm['routes']['seed1']['lc_available']} "
        f"model_end_ebr={arm['routes']['seed1']['ebr']} "
        f"model_end_fmax={arm['routes']['seed1']['fmax_mhz']:.2f}MHz "
        f"model_end_sims={len(arm['sims'])}")


def check_ecp5() -> None:
    """The ECP5 arm's assertion gate: the same steps as check() against the
    ECP5 evidence, plan, derivation and pins."""
    evidence, head, live = open_evidence(ECP5_SCHEMA)
    verify_artifacts_and_commands(evidence, ecp5_plan())

    derived = derive_ecp5()
    validate_ecp5(derived)

    verify_common_agreement(evidence, live)
    smoke = derived["smoke"]
    expect("recorded smoke line", evidence.get("smoke_line"),
           smoke["blocks_line"])
    expect("recorded parity line", evidence.get("parity_line"),
           smoke["parity_line"])
    expect("recorded memory line", evidence.get("memory_line"),
           smoke["memory_line"])
    expect("recorded latencies", evidence.get("latencies_cycles"),
           smoke["latencies"])
    expect("recorded parity", evidence.get("parity"), smoke["parity"])
    expect("recorded memory cases", evidence.get("memory"), smoke["memory"])
    expect("recorded image sha256", evidence.get("image_sha256"),
           derived["image_sha256"])
    expect("recorded ECP5 synthesis", evidence.get("synthesis"),
           derived["synthesis"])
    expect("recorded ECP5 routes", evidence.get("routes"), derived["routes"])
    expect("recorded ECP5 bitstream hashes", evidence.get("bitstream_sha256"),
           derived["bitstreams"])
    expect("recorded gate block", evidence.get("gate"), ecp5_gate_block())

    routes = derived["routes"]
    probe = routes["probe-seed1-a"]
    sha = routes["sha256-icepi-seed1"]
    end = routes["model-end-icepi-seed1"]
    print(
        "F2_ECP5_GATE=PASS assertion_only=YES "
        f"commit={head[:12]} device={ECP5_DEVICE} "
        f"probe_comb={probe['comb']}/{probe['comb_available']} "
        f"probe_ff={probe['flip_flops']} "
        f"probe_ebr={probe['ebr']}/{probe['ebr_available']} "
        f"probe_dsp={probe['dsp']}/{probe['dsp_available']} "
        f"probe_fmax={probe['fmax_mhz']:.2f}MHz "
        f"constraint={ECP5_CONSTRAINT_MHZ:g}MHz "
        f"parity={smoke['parity']['vectors']} "
        f"memory={smoke['memory']['spram_cases'] + smoke['memory']['ebr_cases']} "
        f"fault_cases={smoke['memory']['fault_cases']} "
        f"sha256_icepi_comb={sha['comb']} sha256_icepi_fmax={sha['fmax_mhz']:.2f}MHz "
        f"model_end_icepi_comb={end['comb']} "
        f"model_end_icepi_fmax={end['fmax_mhz']:.2f}MHz "
        f"bitstreams={len(derived['bitstreams'])}")


def check_engine() -> None:
    """The engine arm's assertion gate: the same steps as check() against the
    engine evidence, plan, derivation and pins."""
    evidence, head, live = open_evidence(ENGINE_SCHEMA)
    verify_artifacts_and_commands(evidence, engine_plan())

    derived = derive_engine()
    validate_engine(derived)

    verify_common_agreement(evidence, live)
    smoke = derived["smoke"]
    expect("recorded phase", evidence.get("phase"), ENGINE_TAG)
    expect("recorded vectors line", evidence.get("vectors_line"),
           derived["vectors"]["line"])
    expect("recorded vectors header", evidence.get("vectors_header"),
           derived["vectors_header"])
    expect("recorded vector counts", evidence.get("vectors"),
           {"count": derived["vectors"]["count"],
            "tokens": derived["vectors"]["tokens"]})
    expect("recorded vector file sha256", evidence.get("vectors_sha256"),
           derived["vectors_sha256"])
    expect("recorded pack-check line", evidence.get("pack_check_line"),
           derived["pack_check"]["line"])
    expect("recorded pack-check", evidence.get("pack_check"),
           {"words": derived["pack_check"]["words"],
            "image_bytes": derived["pack_check"]["image_bytes"]})
    expect("recorded image sha256", evidence.get("image_sha256"),
           derived["image_sha256"])
    expect("recorded parity line", evidence.get("parity_line"),
           smoke["parity_line"])
    expect("recorded parity", evidence.get("parity"), smoke["counts"])
    expect("recorded latency spans", evidence.get("latency_spans_cycles"),
           smoke["spans"])
    expect("recorded frame line", evidence.get("frame_line"),
           derived["frame"]["frame_line"])
    expect("recorded frame counts", evidence.get("frame"),
           derived["frame"]["counts"])
    expect("recorded build id", evidence.get("build_id"), derived["build_id"])
    expect("recorded transcript line", evidence.get("protocol_written_line"),
           derived["protocol_written"]["line"])
    expect("recorded transcript counts", evidence.get("protocol_written"),
           {key: derived["protocol_written"][key]
            for key in ("cases", "frames", "wire_bytes", "est_cycles")})
    expect("recorded transcript header", evidence.get("protocol_header"),
           derived["protocol_header"])
    expect("recorded transcript sha256",
           evidence.get("protocol_vectors_sha256"),
           derived["protocol_vectors_sha256"])
    expect("recorded protocol line", evidence.get("protocol_line"),
           derived["protocol"]["protocol_line"])
    expect("recorded protocol counts", evidence.get("protocol"),
           derived["protocol"]["counts"])
    expect("recorded protocol spans", evidence.get("protocol_spans_cycles"),
           derived["protocol"]["spans"])
    expect(f"recorded {ENGINE_TAG} synthesis", evidence.get("synthesis"),
           derived["synthesis"])
    expect(f"recorded {ENGINE_TAG} routes", evidence.get("routes"),
           derived["routes"])
    expect(f"recorded {ENGINE_TAG} bitstream hashes",
           evidence.get("bitstream_sha256"), derived["bitstreams"])
    expect("recorded gate block", evidence.get("gate"), engine_gate_block())

    counts = smoke["counts"]
    protocol = derived["protocol"]["counts"]
    protocol_spans = derived["protocol"]["spans"]
    engine = derived["routes"]["seed1-a"]

    def span(name: str) -> str:
        low, high = protocol_spans[name]
        return f"{low}-{high}"

    print(
        f"{ENGINE_TAG}_GATE=PASS assertion_only=YES "
        f"commit={head[:12]} device={ECP5_DEVICE} "
        f"vectors={counts['vectors']} lane={counts['lane']} "
        f"round={counts['round']} ln={counts['ln']} quant={counts['quant']} "
        f"matvec={counts['matvec']} "
        f"attn={counts['attn']} token={counts['token']} run={counts['run']} "
        f"faults={counts['faults']} degenerate={counts['degenerate']} "
        f"trace_tokens={counts['trace_tokens']} "
        f"pack_check={derived['pack_check']['words']} "
        f"frame_cases={derived['frame']['counts']['cases']} "
        f"protocol_cases={protocol['cases']} "
        f"protocol_frames={protocol['frames']} "
        f"protocol_errors={protocol['errors']} "
        f"protocol_discards={protocol['discards']} "
        f"protocol_runs={protocol['runs']} "
        f"protocol_replays={protocol['replays']} "
        f"protocol_aborts={protocol['aborts']} "
        f"protocol_token_checks={protocol['token_checks']} "
        f"handshake_k={protocol['handshake_k']} "
        f"chunk_ack_latency={span('chunk_ack_latency')} "
        f"run_w8={span('run_w8')} run_w16={span('run_w16')} "
        f"run_w64={span('run_w64')} "
        f"engine_comb={engine['comb']}/{engine['comb_available']} "
        f"engine_ff={engine['flip_flops']} "
        f"engine_ebr={engine['ebr']}/{engine['ebr_available']} "
        f"engine_dsp={engine['dsp']}/{engine['dsp_available']} "
        f"engine_fmax={engine['fmax_mhz']:.2f}MHz "
        f"constraint={ECP5_CONSTRAINT_MHZ:g}MHz "
        f"bitstreams={len(derived['bitstreams'])}")


def print_pins() -> None:
    print("PINNED_INPUT_HASHES = {")
    for path in required_input_paths():
        if path == SELF:
            continue
        print(f"    \"{path}\":\n        \"{sha256(ROOT / path)}\",")
    print("}")


def print_numbers() -> None:
    """Measured values from the artifacts in the build directory, in the form
    the pins above take, for moving them in a reviewed commit."""
    derived = derive()
    synthesis = derived["synthesis"]
    routes = derived["routes"]
    smoke = derived["smoke"]
    lcs = {route["lc"] for route in routes.values()}
    print(f"EXPECTED_LC = {sorted(lcs)}")
    print(f"EXPECTED_LUT4 = {synthesis['lut4']}")
    print(f"EXPECTED_FLIP_FLOPS = {synthesis['flip_flops']}")
    print(f"EXPECTED_CARRY = {synthesis['carry']}")
    print(f"EXPECTED_EBR = {synthesis['ebr']}")
    print(f"EXPECTED_SPRAM = {synthesis['spram']}")
    print(f"EXPECTED_DSP = {synthesis['dsp']}")
    for label in ROUTE_LABELS:
        route = routes[label]
        print(f"# route {label}: lc={route['lc']} ebr={route['ebr']} "
              f"spram={route['spram']} dsp={route['dsp']} "
              f"gb={route['global_buffers']} io={route['io']} "
              f"fmax={route['fmax_mhz']:.2f} constraint={route['constraint_mhz']}")
    print("PUBLISHED_FMAX_MHZ = " + json.dumps(
        {label: round(routes[label]["fmax_mhz"], 2) for label in ROUTE_LABELS},
        indent=4))
    print("EXPECTED_BITSTREAM_SHA256 = " + json.dumps(
        derived["bitstreams"], indent=4))
    print("EXPECTED_BLOCK_RESOURCES = " + json.dumps(
        {name: {key: block[key] for key in
                ("lut4", "flip_flops", "carry", "ebr", "spram", "dsp")}
         for name, block in derived["blocks"].items()}, indent=4))
    print("EXPECTED_LATENCIES = " + json.dumps(smoke["latencies"], indent=4))
    print("EXPECTED_PARITY = " + json.dumps(smoke["parity"], indent=4))
    print("EXPECTED_MEMORY = " + json.dumps(smoke["memory"], indent=4))
    arm = derived["model_end"]
    keys = ("lut4", "flip_flops", "carry", "ebr", "spram", "dsp")
    for name, sim in arm["sims"].items():
        print(f"# {name}: {sim['line']}")
    print("EXPECTED_MODEL_END = " + json.dumps({
        "synthesis": {key: arm["synthesis"][key] for key in keys},
        "blocks": {name: {key: block[key] for key in keys}
                   for name, block in arm["blocks"].items()},
        "routes": {label: {
            "lc": route["lc"], "ebr": route["ebr"], "spram": route["spram"],
            "dsp": route["dsp"], "global_buffers": route["global_buffers"],
            "io": route["io"], "fmax_mhz": round(route["fmax_mhz"], 2)}
            for label, route in arm["routes"].items()},
        "bitstream_sha256": arm["bitstreams"],
    }, indent=4))


def print_numbers_ecp5() -> None:
    """The ECP5 arm's measured values in the form EXPECTED_ECP5 takes."""
    derived = derive_ecp5()
    keys = ("lut4", "ccu2c", "pfumx", "l6mux21", "flip_flops", "ebr", "dsp")
    print(f"# {derived['smoke']['memory_line']}")
    for label, route in derived["routes"].items():
        print(f"# route {label}: comb={route['comb']} ff={route['flip_flops']} "
              f"ebr={route['ebr']} dsp={route['dsp']} io={route['io']} "
              f"fmax={route['fmax_mhz']:.2f} constraint={route['constraint_mhz']}")
    print("EXPECTED_ECP5 = " + json.dumps({
        "memory": derived["smoke"]["memory"],
        "synthesis": {design: {key: resources[key] for key in keys}
                      for design, resources in derived["synthesis"].items()},
        "routes": {label: {
            "comb": route["comb"], "flip_flops": route["flip_flops"],
            "ebr": route["ebr"], "dsp": route["dsp"], "lutram": route["lutram"],
            "io": route["io"], "clock_buffers": route["clock_buffers"],
            "fmax_mhz": round(route["fmax_mhz"], 2)}
            for label, route in derived["routes"].items()},
        "bitstream_sha256": derived["bitstreams"],
    }, indent=4))


def print_numbers_engine() -> None:
    """The engine arm's measured values in the form EXPECTED_ENGINE takes."""
    derived = derive_engine()
    keys = ("lut4", "ccu2c", "pfumx", "l6mux21", "flip_flops", "ebr", "dsp")
    print(f"# {derived['vectors']['line']}")
    print(f"# {derived['pack_check']['line']}")
    print(f"# {derived['smoke']['parity_line']}")
    print(f"# {derived['frame']['frame_line']}")
    print(f"# {derived['protocol_written']['line']}")
    print(f"# {derived['protocol']['protocol_line']}")
    print(f"# {derived['protocol_header']}")
    print(f"# build_id={derived['build_id']}")
    for label, route in derived["routes"].items():
        print(f"# route {label}: comb={route['comb']} ff={route['flip_flops']} "
              f"ebr={route['ebr']} dsp={route['dsp']} io={route['io']} "
              f"fmax={route['fmax_mhz']:.2f} constraint={route['constraint_mhz']}")
    print("EXPECTED_ENGINE = " + json.dumps({
        "vectors": {"count": derived["vectors"]["count"],
                    "tokens": derived["vectors"]["tokens"]},
        "vectors_sha256": derived["vectors_sha256"],
        "parity": derived["smoke"]["counts"],
        "spans": derived["smoke"]["spans"],
        "frame": {key: derived["frame"]["counts"][key]
                  for key in ("cases", "crc", "discards", "escapes")},
        "protocol_vectors_sha256": derived["protocol_vectors_sha256"],
        "protocol_written": {key: derived["protocol_written"][key]
                             for key in ("cases", "frames", "wire_bytes")},
        "protocol": derived["protocol"]["counts"],
        "protocol_spans": derived["protocol"]["spans"],
        "synthesis": {design: {key: resources[key] for key in keys}
                      for design, resources in derived["synthesis"].items()},
        "routes": {label: {
            "comb": route["comb"], "flip_flops": route["flip_flops"],
            "ebr": route["ebr"], "dsp": route["dsp"], "lutram": route["lutram"],
            "io": route["io"], "clock_buffers": route["clock_buffers"],
            "fmax_mhz": round(route["fmax_mhz"], 2)}
            for label, route in derived["routes"].items()},
        "bitstream_sha256": derived["bitstreams"],
    }, indent=4))


ARM_BUILDS = {"f2": F2_BUILD, "ecp5": ECP5_BUILD, ENGINE_ARM: ENGINE_BUILD}
GATE_LINES = {"f2": "F2_GATE", "ecp5": "F2_ECP5_GATE",
              ENGINE_ARM: f"{ENGINE_TAG}_GATE"}


def select_arm(name: str) -> None:
    global ARM, BUILD, EVIDENCE
    ARM = name
    BUILD = ARM_BUILDS[name]
    EVIDENCE = BUILD / "evidence.json"


ACTIONS = {
    "build": build,
    "check": check,
    # Writes only the identity include, so modules outside the F2 flow (the
    # MODEL_END comparator, the Icepi tops) can be linted and simulated
    # against the tracked identity without a full producer run.
    "header": identity_header,
    "pins": print_pins,
    "numbers": print_numbers,
    "build-ecp5": build_ecp5,
    "check-ecp5": check_ecp5,
    "numbers-ecp5": print_numbers_ecp5,
    f"build-{ENGINE_ARM}": build_engine,
    f"check-{ENGINE_ARM}": check_engine,
    f"numbers-{ENGINE_ARM}": print_numbers_engine,
}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=tuple(ACTIONS))
    args = parser.parse_args()
    if args.action.endswith("-ecp5"):
        select_arm("ecp5")
    elif args.action.endswith(f"-{ENGINE_ARM}"):
        select_arm(ENGINE_ARM)
    try:
        ACTIONS[args.action]()
    except (GateError, OSError, ValueError, KeyError) as exc:
        print(f"{GATE_LINES[ARM]}=FAIL error={exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
