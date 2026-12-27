# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić

CC ?= cc
PYTHON ?= python3
# -Wno-unused-function: bitgpt_model.h defines gelu, run_op and truth, and no
# single translation unit calls all three, so -Wall -Wextra reported four
# unused-function warnings per build under both gcc and clang.  The header is
# byte-pinned by ORACLE.sha256, so the suppression belongs here and not in it.
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-function
# Forced, not defaults: a CPPFLAGS or CFLAGS set in the shell must not drop
# include/ or the C11 and -fwrapv build that docs/ORACLE_SEMANTICS.md assumes.
ALL_CPPFLAGS = $(strip -Iinclude $(CPPFLAGS))
ALL_CFLAGS = $(strip $(CFLAGS) -std=c11 -D_POSIX_C_SOURCE=200809L -fwrapv)

# The board's serial device.  Auto-detected, first match wins, macOS naming
# before Linux; every recipe that opens it runs require-icepi-port first, so a
# machine with no adapter attached gets a hint instead of a missing path.
# Override when more than one adapter is present:
#   make model-end-icepi-check ICEPI_PORT=/dev/cu.usbserial-XXXX
ICEPI_PORT ?= $(firstword $(wildcard /dev/cu.usbserial-* /dev/ttyUSB* /dev/ttyACM*))
define require-icepi-port
@test -n "$(ICEPI_PORT)" || { \
	echo "no serial device found; set ICEPI_PORT=/dev/... ; macOS /dev/cu.usbserial-*, Linux /dev/ttyUSB*" >&2; \
	exit 1; \
}
@echo "using ICEPI_PORT=$(ICEPI_PORT)"
endef

BUILD_DIR := build/development
FPGA_DIR := $(BUILD_DIR)/fpga
MODEL := models/alu_d32_relu_s1337.h
HEADERS := include/fp_math.h include/bitgpt_model.h include/model_int.h $(MODEL)
GELU_HEADERS := experiments/model_int.h models/alu_d32_gelu_s1337.h include/fp_math.h include/bitgpt_model.h
MUTATIONS := experiments/mutations/check.py
TRANSFORMS := experiments/transformations/check.py

.PHONY: calc demo experiments-manifest prove-gelu prove-gelu-portable replay

.PHONY: sha256-icepi-hex sha256-icepi-sim sha256-icepi sha256-icepi-load sha256-icepi-check \
	sha256-icepi-fault sha256-icepi-fault-load sha256-icepi-fault-check all help python-version manifest params-check links-check battery prove prove-portable check check-full image image-check \
	f2-build f2-check f2-gate f2-tamper f2-pins f2-numbers sha256-sim sha256-lint \
	f2-build-ecp5 f2-check-ecp5 f2-gate-ecp5 f2-numbers-ecp5 f2-tamper-ecp5 f2-icepi-sim f2-icepi f2-icepi-load \
	f6-engine-lint f6-build f6-check f6-gate f6-numbers f6-tamper \
	f7-selftest f7-silicon \
	uart-rx-sim model-end-sim model-end-fit-sim model-end-icepi-hex model-end-icepi-sim model-end-icepi \
	model-end-icepi-load model-end-icepi-check model-end-icepi-fault \
	model-end-icepi-fault-load model-end-icepi-fault-check clean

.DEFAULT_GOAL := all

# `make help` is first because it is what a reader wants first; .DEFAULT_GOAL
# above keeps a bare `make` building the oracle binaries, as it always has.
help:
	@echo 'Int-BitGPT. Bare `make` builds the two oracle binaries.'
	@echo ''
	@echo 'Oracle'
	@echo '  all               build bitgpt_int and bitgpt_verify (the default)'
	@echo '  manifest          verify the five byte-pinned oracle files'
	@echo '  params-check      re-derive the parameter counts from the pinned header'
	@echo '  battery           the 100-trial battery, native and portable, compared'
	@echo '  prove             the induction certificate'
	@echo '  prove-portable    the certificate on the portable fixed-point backend'
	@echo '  check             manifest + params-check + battery + prove'
	@echo '  check-full        check + prove-portable + prove-gelu + demo'
	@echo ''
	@echo 'Two checkpoints and the experiments'
	@echo '  calc              build calc (ReLU) and calc-gelu in $(BUILD_DIR)'
	@echo '  demo              run both models, validate tables and show both failures'
	@echo '  experiments-manifest  check the experiment code, model and table hashes'
	@echo '  prove-gelu        run the all-width certificate on the experiment parent'
	@echo '  prove-gelu-portable  the same on the portable backend (optional)'
	@echo '  replay            recompute the readout, repeat batteries, one single edit'
	@echo '                    and the 16- and 32-coordinate transformations (minutes)'
	@echo ''
	@echo 'Model image'
	@echo '  image             pack the model image into build/development/fpga'
	@echo '  image-check       assert the tracked image identity and the pack round trip'
	@echo ''
	@echo 'The six gates (ten minutes, clean tree and the pinned toolchain)'
	@echo '  f2-gate           the UP5K memory/arithmetic probe and the MODEL_END arm'
	@echo '  f2-gate-ecp5      the same probe on the LFE5U-25F, and two Icepi test designs'
	@echo '  f6-gate           the inference engine and the protocol device on the LFE5U-25F'
	@echo '  f2-tamper         f2-check must refuse six forged evidence sets'
	@echo '  f2-tamper-ecp5    f2-check-ecp5 must refuse five'
	@echo '  f6-tamper         f6-check must refuse twelve'
	@echo ''
	@echo 'Gate halves and pin helpers'
	@echo '  f2-build f2-check              producer / asserter, UP5K arm'
	@echo '  f2-build-ecp5 f2-check-ecp5    producer / asserter, ECP5 arm'
	@echo '  f6-build f6-check              producer / asserter, engine arm'
	@echo '  f2-pins                        print the pinned input table'
	@echo '  f2-numbers f2-numbers-ecp5 f6-numbers'
	@echo '                                 print measured numbers as the gate pins them'
	@echo '  BITGPT_ALLOW_UNPINNED_TOOLS=1  producers only: warn instead of stopping on'
	@echo '                                 an unpinned tool version, then assert what'
	@echo '                                 the design determines and report what the'
	@echo '                                 tools do, tagging the line tools=unpinned.'
	@echo '                                 The gates and tampers refuse the variable'
	@echo '                                 and any record made under it.'
	@echo '                                 EVIDENCE.md, two tiers'
	@echo ''
	@echo 'Silicon'
	@echo '  f7-selftest       every protocol-host check that needs no board'
	@echo '  f7-silicon        load the pinned bitstream and drive the protocol'
	@echo '                    ICEPI_PORT=<serial port>; volatile SRAM, never flash'
	@echo ''
	@echo 'Development: vectors, simulation, lint, synthesis'
	@echo '  f6-vectors f6-protocol-vectors'
	@echo '  f6-engine-sim f6-frame-sim f6-protocol-sim f6-protocol-sim-fast'
	@echo '  f6-engine-lint f6-frame-lint f6-protocol-lint f6-icepi-lint'
	@echo '  f6-protocol-synth f6-icepi'
	@echo '  sha256-sim uart-rx-sim model-end-sim model-end-fit-sim sha256-lint'
	@echo '  f2-icepi-sim f2-icepi f2-icepi-load'
	@echo ''
	@echo 'Board test designs (volatile SRAM loads only)'
	@echo '  sha256-icepi-hex sha256-icepi-sim sha256-icepi sha256-icepi-load'
	@echo '  sha256-icepi-check   and the sha256-icepi-fault* variants'
	@echo '  model-end-icepi-hex model-end-icepi-sim model-end-icepi'
	@echo '  model-end-icepi-load model-end-icepi-check'
	@echo '                       and the model-end-icepi-fault* variants'
	@echo ''
	@echo 'Other'
	@echo '  links-check       every relative link in the tracked docs resolves'
	@echo '  clean             remove build/development'
	@echo ''
	@echo 'Start here: ports/fpga/PORTING_GUIDE.md and ports/fpga/EVIDENCE.md'

all: $(BUILD_DIR)/bitgpt_int $(BUILD_DIR)/bitgpt_verify

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/bitgpt_int: src/bitgpt_int.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) -o $@ $<

$(BUILD_DIR)/bitgpt_int_portable: src/bitgpt_int.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) -DFP_MATH_FORCE_PORTABLE $(ALL_CFLAGS) -o $@ $<

$(BUILD_DIR)/bitgpt_verify: src/bitgpt_verify.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) -o $@ $<

$(BUILD_DIR)/bitgpt_verify_portable: src/bitgpt_verify.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) -DFP_MATH_FORCE_PORTABLE $(ALL_CFLAGS) -o $@ $<

# The scripts need Python 3.10 or newer.  The user-facing targets check it
# first, so an older interpreter stops with one line instead of a traceback.
python-version:
	@$(PYTHON) -c 'import sys; sys.exit(0 if sys.version_info >= (3, 10) else "Python 3.10 or newer is required, found %s. Pass PYTHON=<newer interpreter> to make." % sys.version.split()[0])'

manifest:
	$(PYTHON) tools/check_oracle_hashes.py

# The parameter counts every document quotes, re-derived from the pinned model
# header and compared with models/manifest.json.  Text parsing only, so it
# needs no compiler and cannot drift with one.
params-check:
	$(PYTHON) tools/count_params.py --check --quiet

# Every relative link in the tracked documentation, including its #anchors.
links-check: python-version
	$(PYTHON) tools/check_links.py

battery: $(BUILD_DIR)/bitgpt_int $(BUILD_DIR)/bitgpt_int_portable
	$(BUILD_DIR)/bitgpt_int 100 > $(BUILD_DIR)/battery-native.txt
	$(BUILD_DIR)/bitgpt_int_portable 100 > $(BUILD_DIR)/battery-portable.txt
	cmp $(BUILD_DIR)/battery-native.txt $(BUILD_DIR)/battery-portable.txt
	grep -q "golden hash: 67075bf733e8e838" $(BUILD_DIR)/battery-native.txt
	@echo "BATTERY=PASS hash=67075bf733e8e838 native=portable"

prove: $(BUILD_DIR)/bitgpt_verify
	$(BUILD_DIR)/bitgpt_verify > $(BUILD_DIR)/certificate-native.txt
	grep -q "model fingerprint 85a1925897161e9b" $(BUILD_DIR)/certificate-native.txt
	grep -q "CERTIFICATE: all selected ops proven exact" $(BUILD_DIR)/certificate-native.txt
	@echo "PROOF=PASS fingerprint=85a1925897161e9b backend=native"

prove-portable: $(BUILD_DIR)/bitgpt_verify_portable
	$(BUILD_DIR)/bitgpt_verify_portable > $(BUILD_DIR)/certificate-portable.txt
	grep -q "model fingerprint 85a1925897161e9b" $(BUILD_DIR)/certificate-portable.txt
	grep -q "CERTIFICATE: all selected ops proven exact" $(BUILD_DIR)/certificate-portable.txt
	@echo "PROOF=PASS fingerprint=85a1925897161e9b backend=portable"

check: python-version manifest params-check battery prove

check-full: python-version check prove-portable prove-gelu demo

# The selection header in experiments/ must win over the ReLU default.
$(BUILD_DIR)/calc: src/calc.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) -o $@ $<

$(BUILD_DIR)/calc-gelu: src/calc.c $(GELU_HEADERS) | $(BUILD_DIR)
	$(CC) -Iexperiments $(ALL_CPPFLAGS) $(ALL_CFLAGS) -o $@ $<

calc: $(BUILD_DIR)/calc $(BUILD_DIR)/calc-gelu

experiments-manifest: manifest
	$(PYTHON) tools/check_oracle_hashes.py --experiments

demo: python-version experiments-manifest calc
	@$(BUILD_DIR)/calc add 8 123 55
	@$(BUILD_DIR)/calc-gelu add 8 123 55
	@echo
	@echo 'Four changes in the GELU output layer'
	@$(PYTHON) -u $(MUTATIONS) --example
	@echo
	@echo 'Coordinate changes in the GELU model'
	@$(PYTHON) -u $(TRANSFORMS) --example

$(BUILD_DIR)/verify-gelu: experiments/mutations/readout/bitgpt_verify.c $(GELU_HEADERS) | $(BUILD_DIR)
	$(CC) -Iexperiments $(ALL_CPPFLAGS) $(ALL_CFLAGS) -o $@ $<

prove-gelu: experiments-manifest $(BUILD_DIR)/verify-gelu
	$(BUILD_DIR)/verify-gelu > $(BUILD_DIR)/certificate-gelu.txt
	grep -q "model fingerprint 2029174846cf3fa4" $(BUILD_DIR)/certificate-gelu.txt
	grep -q "CERTIFICATE: all selected ops proven exact" $(BUILD_DIR)/certificate-gelu.txt
	@echo "PROOF=PASS fingerprint=2029174846cf3fa4 checkpoint=GELU"

$(BUILD_DIR)/verify-gelu-portable: experiments/mutations/readout/bitgpt_verify.c $(GELU_HEADERS) | $(BUILD_DIR)
	$(CC) -Iexperiments $(ALL_CPPFLAGS) -DFP_MATH_FORCE_PORTABLE $(ALL_CFLAGS) -o $@ $<

prove-gelu-portable: experiments-manifest $(BUILD_DIR)/verify-gelu-portable
	$(BUILD_DIR)/verify-gelu-portable > $(BUILD_DIR)/certificate-gelu-portable.txt
	grep -q "model fingerprint 2029174846cf3fa4" $(BUILD_DIR)/certificate-gelu-portable.txt
	grep -q "CERTIFICATE: all selected ops proven exact" $(BUILD_DIR)/certificate-gelu-portable.txt
	@echo "PROOF=PASS fingerprint=2029174846cf3fa4 checkpoint=GELU backend=portable"

replay: python-version experiments-manifest
	$(PYTHON) -u $(MUTATIONS) --readout --repeat --single 0
	$(PYTHON) -u $(TRANSFORMS) --replay prefix 0 16
	$(PYTHON) -u $(TRANSFORMS) --replay prefix 0 32

# pack_model is the one translation unit that does not use the pinned model
# header's M_OP_NAMES table, which gcc reports under -Wunused-variable (clang
# does not warn at all).  Scoped to this recipe rather than added to CFLAGS, so
# a genuinely unused variable elsewhere still shows up.
$(BUILD_DIR)/pack_model: ports/fpga/tools/pack_model.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) -Wno-unused-variable -o $@ $<

image: $(BUILD_DIR)/pack_model
	mkdir -p $(FPGA_DIR)
	$(BUILD_DIR)/pack_model $(FPGA_DIR)

image-check: python-version image
	$(PYTHON) ports/fpga/tools/check_image.py $(FPGA_DIR) --battery
	rm -rf -- $(FPGA_DIR)/stability-a $(FPGA_DIR)/stability-b
	mkdir -p $(FPGA_DIR)/stability-a $(FPGA_DIR)/stability-b
	$(BUILD_DIR)/pack_model $(FPGA_DIR)/stability-a > $(FPGA_DIR)/stability-a/pack.txt
	$(BUILD_DIR)/pack_model $(FPGA_DIR)/stability-b > $(FPGA_DIR)/stability-b/pack.txt
	for f in model_image.bin canonical.bin canonical_betas.bin; do \
		cmp $(FPGA_DIR)/stability-a/$$f $(FPGA_DIR)/stability-b/$$f || exit 1; \
		cmp $(FPGA_DIR)/stability-a/$$f $(FPGA_DIR)/$$f || exit 1; \
	done
	@echo "IMAGE_STABILITY=PASS two clean packs byte-identical on all three artifacts"

# F2 keeps production and assertion separate.  f2-build writes only ignored
# development artifacts; f2-check never invokes synthesis or simulation and
# accepts only evidence produced from the current clean commit.
f2-build:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py build

f2-check:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py check

f2-gate:
	$(MAKE) f2-build
	$(MAKE) f2-check

# f2-tamper proves the assertion gate refuses forged evidence.  It works in a
# detached worktree below build/development/f2-tamper and must print
# F2_TAMPER=PASS with the control passing and every forgery failing.  f2-pins
# and f2-numbers print the input-hash table and the measured numbers in the
# form the gate pins them, for moving the pins in a reviewed commit.
f2-tamper:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_tamper.py

f2-pins:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py pins

f2-numbers:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py numbers

# The ECP5 arm of the same gate (work item T5): the F2 probe with the
# footprint-sized EBR adapter (BITGPT_F2_MEMORY_EBR) and the two Icepi test
# tops, simulated, synthesised with synth_ecp5 and routed strictly on the
# Icepi Zero (LFE5U-25F) at 50 MHz, produced below build/development/f2-ecp5
# and asserted the same way.  Its numbers are ECP5 cells, never an iCE40 LC.
f2-build-ecp5:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py build-ecp5

f2-check-ecp5:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py check-ecp5

f2-gate-ecp5:
	$(MAKE) f2-build-ecp5
	$(MAKE) f2-check-ecp5

f2-numbers-ecp5:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py numbers-ecp5

f2-tamper-ecp5:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_tamper.py ecp5

# The F6 engine arm: vectors and the host/device protocol transcript from the
# pinned oracle header, the sequencer-wrapped engine (F4's units plus
# attention, embedding and the token/run sequencer) simulated against the
# vectors with the packed image in its footprint, the producer's weight
# packing checked against the image, the protocol device simulated against the
# transcript over a bit-banged serial line at the board's divisor, and the
# protocol board top synthesised twice and routed three times on the Icepi
# Zero (F6_PROTOCOL.md).  build writes only below build/development/f6.
f6-build:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py build-f6

f6-check:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py check-f6

f6-gate:
	$(MAKE) f6-build
	$(MAKE) f6-check

f6-numbers:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py numbers-f6

f6-tamper:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_tamper.py f6


# F7 takes the device the F6 arm builds and puts it on the board.
# f7-selftest touches no board: it runs the host's CRC and SLIP known answers
# and rebuilds five complete frames, comparing them against the byte strings
# the F6 gate itself emitted in protocol_vectors.txt, so the encoder is pinned
# to the gate's own bytes before it is ever pointed at silicon.  f7-silicon
# needs the Icepi Zero attached: it detects the part, checks the SHA-256 of the
# F6 gate's route-seed1-a.bit, loads that bitstream into SRAM (volatile, never
# -f, which would write the board's flash), and then drives one sequence over
# the FT231X -- HELLO, STATUS, the 27,312-byte model image, STATUS, the nine
# RUN-drivable engine vectors, the 125-case protocol transcript, STATUS, RESET,
# HELLO -- printing one F7_SILICON line whose every field it has asserted.
# F7_SILICON.md is the record.  Both write only below build/development/f7.
F7_DIR := $(BUILD_DIR)/f7
F7_BITSTREAM := $(BUILD_DIR)/f6/route-seed1-a.bit
F7_BITSTREAM_SHA256 := f29f1cf20d66ff6f9f52f695ccf9264c4934433dc41f096bf2beb3b97d3f2a23
F7_IMAGE := $(BUILD_DIR)/f6/image/model_image.bin
F7_VECTORS := $(BUILD_DIR)/f6/engine_vectors.txt
F7_TRANSCRIPT := $(BUILD_DIR)/f6/protocol_vectors.txt

f7-selftest: python-version
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/protocol_host.py \
		--out $(F7_DIR) selftest

f7-silicon: SHELL := /bin/bash
f7-silicon:
	$(require-icepi-port)
	mkdir -p $(F7_DIR)
	set -o pipefail; openFPGALoader -b icepi-zero --detect 2>&1 \
		| tee $(F7_DIR)/detect.log
	shasum -a 256 $(F7_BITSTREAM) | grep -q '^$(F7_BITSTREAM_SHA256) ' \
		|| { echo "F7_SILICON=FAIL failing=bitstream"; exit 1; }
	openFPGALoader -b icepi-zero $(F7_BITSTREAM)
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/protocol_host.py \
		--port $(ICEPI_PORT) --out $(F7_DIR) --settle 2 silicon \
		--detect-log $(F7_DIR)/detect.log --bitstream $(F7_BITSTREAM) \
		--image $(F7_IMAGE) --vectors $(F7_VECTORS) \
		--transcript $(F7_TRANSCRIPT)


# Serialized SHA-256 and the MODEL_END path: development runs of the
# simulations the F2 gate's MODEL_END arm also runs and pins (f2_gate.py,
# MODEL_END_SIMS), plus the lint of the development P&R harness and of the
# gated fit probe.  The gate is the enforcement; these targets are for
# iterating on the RTL before moving its pins.
SHA256_SIM_DIR := $(BUILD_DIR)/sha256

sha256-sim: image
	rm -rf -- $(SHA256_SIM_DIR)
	verilator --cc --exe --build -Wall -O2 -Iports/fpga/rtl \
		--Mdir $(SHA256_SIM_DIR) --top-module bitgpt_sha256_serial \
		ports/fpga/rtl/bitgpt_sha256_serial.sv ports/fpga/sim/sha256_tb.cpp \
		-o sha256_tb
	$(SHA256_SIM_DIR)/sha256_tb $(FPGA_DIR)/model_image.bin

# T3.3: the UART receiver at the four divisors the port uses.
UART_RX_SIM_DIR := $(BUILD_DIR)/uart_rx

uart-rx-sim:
	rm -rf -- $(UART_RX_SIM_DIR)
	verilator --cc --exe --build -Wall -Wno-DECLFILENAME -O2 -Iports/fpga/rtl \
		--Mdir $(UART_RX_SIM_DIR) --top-module bitgpt_uart_rx_sim_top \
		ports/fpga/rtl/bitgpt_uart_rx.sv ports/fpga/sim/bitgpt_uart_rx_sim_top.sv \
		ports/fpga/sim/uart_rx_tb.cpp -o uart_rx_tb
	$(UART_RX_SIM_DIR)/uart_rx_tb

# T3.2: the MODEL_END path with every fault PROTOCOL.md names, injected one at
# a time and in combination, against the pinned image.
MODEL_END_SIM_DIR := $(BUILD_DIR)/model_end

model-end-sim: image
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	rm -rf -- $(MODEL_END_SIM_DIR)
	verilator --cc --exe --build -Wall -Wno-DECLFILENAME -O2 -Iports/fpga/rtl \
		-I$(BUILD_DIR)/f2/include --Mdir $(MODEL_END_SIM_DIR) \
		--top-module bitgpt_model_end_path \
		ports/fpga/rtl/bitgpt_sha256_serial.sv ports/fpga/rtl/bitgpt_model_end_check.sv \
		ports/fpga/rtl/bitgpt_model_end_path.sv ports/fpga/sim/model_end_tb.cpp -o model_end_tb
	$(MODEL_END_SIM_DIR)/model_end_tb $(FPGA_DIR)/model_image.bin

# T3.5: the UP5K fit probe of the MODEL_END path on the pinned PCF pins, the
# host side played over the UART at 1 Mbaud (divisor 12 at 12 MHz).
MODEL_END_FIT_DIR := $(BUILD_DIR)/model_end_fit
MODEL_END_FIT_SOURCES := ports/fpga/rtl/donor/reset_synchronizer.sv \
	ports/fpga/rtl/bitgpt_sha256_serial.sv \
	ports/fpga/rtl/bitgpt_model_end_check.sv \
	ports/fpga/rtl/bitgpt_model_end_path.sv \
	ports/fpga/rtl/bitgpt_uart_rx.sv \
	ports/fpga/rtl/bitgpt_uart_tx.sv \
	ports/fpga/rtl/bitgpt_model_end_fit_top.sv

model-end-fit-sim: image
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	rm -rf -- $(MODEL_END_FIT_DIR)
	verilator --cc --exe --build -Wall -Wno-DECLFILENAME -Wno-SYNCASYNCNET -O2 \
		-Iports/fpga/rtl -I$(BUILD_DIR)/f2/include --Mdir $(MODEL_END_FIT_DIR) \
		--top-module bitgpt_model_end_fit_top -GCLKS_PER_BIT=12 -GIDLE_LOG2=14 \
		$(MODEL_END_FIT_SOURCES) ports/fpga/sim/model_end_fit_tb.cpp -o model_end_fit_tb
	$(MODEL_END_FIT_DIR)/model_end_fit_tb $(FPGA_DIR)/model_image.bin 12 14

sha256-lint:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	verilator --lint-only --timing -Wall -Wno-DECLFILENAME -Wno-SYNCASYNCNET \
		-Iports/fpga/rtl -I$(BUILD_DIR)/f2/include \
		--top-module bitgpt_model_end_fit_top $(MODEL_END_FIT_SOURCES)
	verilator --lint-only --timing -Wall -Wno-DECLFILENAME -Wno-SYNCASYNCNET \
		-Iports/fpga/rtl --top-module bitgpt_sha256_fit_top \
		ports/fpga/rtl/donor/reset_synchronizer.sv \
		ports/fpga/rtl/bitgpt_sha256_serial.sv \
		ports/fpga/rtl/bitgpt_sha256_fit_top.sv
	verilator --lint-only -Wall -I$(BUILD_DIR)/f2/include \
		--top-module bitgpt_model_end_check \
		ports/fpga/rtl/bitgpt_model_end_check.sv

# T5.2 development loop for the F2 probe on the Icepi Zero's ECP5: the blocks
# testbench against the EBR adapter, then lint, synth_ecp5, nextpnr-ecp5 on the
# Icepi LPF and ecppack.  The gate's ECP5 arm (f2-gate-ecp5) is the
# enforcement; these targets are for iterating on the RTL before moving its
# pins.  f2-icepi-load is a volatile SRAM load (never -f) and touches the
# board, so it runs only with the maintainer's approval.
F2_ICEPI_DIR := $(BUILD_DIR)/f2_icepi
F2_LANE_SOURCES := ports/fpga/rtl/donor/limb_mul16.sv \
	ports/fpga/rtl/donor/limb_scratch_ram.sv \
	ports/fpga/rtl/donor/reciprocal_divider.sv \
	ports/fpga/rtl/donor/wide_register_file.sv \
	ports/fpga/rtl/bitgpt_wide_mul_serial.sv \
	ports/fpga/rtl/bitgpt_signed_divider.sv \
	ports/fpga/rtl/bitgpt_nonlinear_controller.sv \
	ports/fpga/rtl/bitgpt_fixed_math_lane.sv
F2_ICEPI_SOURCES := $(F2_LANE_SOURCES) \
	ports/fpga/rtl/donor/reset_synchronizer.sv \
	ports/fpga/rtl/bitgpt_ternary_accumulator.sv \
	ports/fpga/rtl/bitgpt_ebr_bank.sv \
	ports/fpga/rtl/bitgpt_ebr64.sv \
	ports/fpga/rtl/bitgpt_f2_fit_top.sv \
	ports/fpga/rtl/bitgpt_f2_icepi_top.sv
F2_ICEPI_SIM_SOURCES := $(F2_LANE_SOURCES) \
	ports/fpga/rtl/bitgpt_ternary_accumulator.sv \
	ports/fpga/rtl/bitgpt_ebr_bank.sv \
	ports/fpga/rtl/bitgpt_ebr64.sv \
	ports/fpga/sim/bitgpt_f2_blocks_sim_top.sv

# --- The sequencer-wrapped engine (LayerNorm, quantizer, lane port, matvec,
#     attention, embedding, token and run sequencing).  The F6 development
#     targets below and the F6 gate arm read the same source list; the F6
#     protocol device wraps it unchanged.
ENGINE_RTL_SOURCES := $(F2_LANE_SOURCES) \
	ports/fpga/rtl/bitgpt_ternary_accumulator.sv \
	ports/fpga/rtl/bitgpt_ebr_bank.sv \
	ports/fpga/rtl/bitgpt_ebr64.sv \
	ports/fpga/rtl/bitgpt_lane_port.sv \
	ports/fpga/rtl/bitgpt_round_clamp.sv \
	ports/fpga/rtl/bitgpt_layernorm_unit.sv \
	ports/fpga/rtl/bitgpt_quantizer_unit.sv \
	ports/fpga/rtl/bitgpt_matvec_unit.sv \
	ports/fpga/rtl/bitgpt_attention_unit.sv \
	ports/fpga/rtl/bitgpt_embed_unit.sv \
	ports/fpga/rtl/bitgpt_engine.sv \
	ports/fpga/rtl/bitgpt_sequencer.sv
ENGINE_SIM_SOURCES := $(ENGINE_RTL_SOURCES) ports/fpga/sim/bitgpt_engine_sim_top.sv
ENGINE_VERILATOR_FLAGS := --cc --exe --build --timing -Wall -Wno-DECLFILENAME \
	-Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM

# --- F6 producer (S3) ---
# F6 reuses the F5 engine vectors byte for byte (only the phase tag differs) and
# adds the protocol transcript: every expected reply byte in it is derived from
# ports/fpga/PROTOCOL.md and from the packed model image, never from the RTL.
.PHONY: f6-vectors f6-protocol-vectors f6-engine-sim

F6_DIR := $(BUILD_DIR)/f6-dev

$(F6_DIR):
	mkdir -p $@

$(F6_DIR)/fpga_vectors: ports/fpga/tools/fpga_vectors.c $(HEADERS) | $(F6_DIR)
	$(CC) $(ALL_CPPFLAGS) $(ALL_CFLAGS) -Wno-unused-function -o $@ $<

$(F6_DIR)/image/model_image.bin: $(BUILD_DIR)/pack_model | $(F6_DIR)
	mkdir -p $(F6_DIR)/image
	$(BUILD_DIR)/pack_model $(F6_DIR)/image > $(F6_DIR)/image/pack.txt

f6-vectors: $(F6_DIR)/fpga_vectors
	$(F6_DIR)/fpga_vectors f6 $(F6_DIR)/engine_vectors.txt

# the transcript pins the image identity it was produced against, so the image
# is a prerequisite, not an argument the caller chooses
f6-protocol-vectors: $(F6_DIR)/fpga_vectors $(F6_DIR)/image/model_image.bin
	$(F6_DIR)/fpga_vectors f6-protocol $(F6_DIR)/protocol_vectors.txt \
		--image $(F6_DIR)/image/model_image.bin

f6-engine-sim: f6-vectors $(F6_DIR)/image/model_image.bin
	rm -rf -- $(F6_DIR)/sim
	verilator $(ENGINE_VERILATOR_FLAGS) --top-module bitgpt_engine_sim_top --Mdir $(F6_DIR)/sim \
		-CFLAGS "-std=c++17 -O2 -fwrapv" $(ENGINE_SIM_SOURCES) ports/fpga/sim/engine_tb.cpp
	$(F6_DIR)/sim/Vbitgpt_engine_sim_top $(F6_DIR)/engine_vectors.txt $(F6_DIR)/image/model_image.bin
# --- end F6 producer (S3) ---

f6-engine-lint:
	verilator --lint-only --timing -Wall -Wno-DECLFILENAME -Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM \
		--top-module bitgpt_engine_sim_top $(ENGINE_SIM_SOURCES)
	verilator --lint-only --timing -Wall -Wno-DECLFILENAME -Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM \
		-Wno-SYNCASYNCNET --top-module bitgpt_engine_icepi_top $(ENGINE_RTL_SOURCES) \
		ports/fpga/rtl/donor/reset_synchronizer.sv ports/fpga/rtl/bitgpt_engine_icepi_top.sv

# --- F6 transport blocks (S1) ---
# CRC-16/CCITT-FALSE, SLIP framing and the frame receiver/transmitter, driven
# through the real UARTs by a bit-banged serial line at the divisor
# PROTOCOL.md:28-30 pins for the Icepi Zero.  Development only: every output
# lands under build/development/f6-dev/frame.
.PHONY: f6-frame-lint f6-frame-sim

F6_FRAME_DIR := $(BUILD_DIR)/f6-dev/frame
F6_FRAME_CLKS := 434
F6_FRAME_RTL_SOURCES := ports/fpga/rtl/bitgpt_uart_rx.sv \
	ports/fpga/rtl/bitgpt_uart_tx.sv \
	ports/fpga/rtl/bitgpt_crc16.sv \
	ports/fpga/rtl/bitgpt_slip_rx.sv \
	ports/fpga/rtl/bitgpt_slip_tx.sv \
	ports/fpga/rtl/bitgpt_frame_rx.sv \
	ports/fpga/rtl/bitgpt_frame_tx.sv
F6_FRAME_SIM_SOURCES := $(F6_FRAME_RTL_SOURCES) ports/fpga/sim/bitgpt_frame_sim_top.sv
F6_FRAME_LINT_FLAGS := --lint-only --timing -Wall -Wno-DECLFILENAME -Wno-UNUSEDSIGNAL \
	-Wno-UNUSEDPARAM
F6_FRAME_VERILATOR_FLAGS := --cc --exe --build --timing -Wall -Wno-DECLFILENAME \
	-Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM

f6-frame-lint:
	verilator $(F6_FRAME_LINT_FLAGS) --top-module bitgpt_frame_sim_top $(F6_FRAME_SIM_SOURCES)
	verilator $(F6_FRAME_LINT_FLAGS) --top-module bitgpt_crc16 ports/fpga/rtl/bitgpt_crc16.sv
	verilator $(F6_FRAME_LINT_FLAGS) --top-module bitgpt_slip_rx ports/fpga/rtl/bitgpt_slip_rx.sv
	verilator $(F6_FRAME_LINT_FLAGS) --top-module bitgpt_slip_tx ports/fpga/rtl/bitgpt_slip_tx.sv
	verilator $(F6_FRAME_LINT_FLAGS) --top-module bitgpt_frame_rx ports/fpga/rtl/bitgpt_crc16.sv \
		ports/fpga/rtl/bitgpt_slip_rx.sv ports/fpga/rtl/bitgpt_frame_rx.sv
	verilator $(F6_FRAME_LINT_FLAGS) --top-module bitgpt_frame_tx ports/fpga/rtl/bitgpt_crc16.sv \
		ports/fpga/rtl/bitgpt_slip_tx.sv ports/fpga/rtl/bitgpt_frame_tx.sv

f6-frame-sim:
	rm -rf -- $(F6_FRAME_DIR)/sim
	mkdir -p $(F6_FRAME_DIR)
	verilator $(F6_FRAME_VERILATOR_FLAGS) --top-module bitgpt_frame_sim_top \
		-GCLKS_PER_BIT=$(F6_FRAME_CLKS) --Mdir $(F6_FRAME_DIR)/sim \
		-CFLAGS "-std=c++17 -O2 -fwrapv -DF6_CLKS_PER_BIT=$(F6_FRAME_CLKS)" \
		$(F6_FRAME_SIM_SOURCES) ports/fpga/sim/frame_tb.cpp
	$(F6_FRAME_DIR)/sim/Vbitgpt_frame_sim_top
# --- end F6 transport blocks (S1) ---

# --- F6 protocol core (S2) ---
# The protocol device of ports/fpga/PROTOCOL.md: the S1 transport, the
# negotiation and state machine, the model loader and the run controller, over
# the F5 engine.  The engine sources are reused byte for byte, so the F6
# engine-parity line stays F5's.  Development only: every output lands under
# build/development/f6-dev/protocol.
.PHONY: f6-protocol-lint f6-protocol-sim f6-protocol-sim-fast f6-protocol-synth

F6_PROTO_DIR := $(BUILD_DIR)/f6-dev/protocol
F6_PROTO_CLKS := 434
F6_PROTO_FAST_CLKS := 16
F6_PROTO_INC := $(BUILD_DIR)/f6-dev/include
F6_PROTO_RTL_SOURCES := $(ENGINE_RTL_SOURCES) \
	ports/fpga/rtl/bitgpt_uart_rx.sv \
	ports/fpga/rtl/bitgpt_uart_tx.sv \
	ports/fpga/rtl/bitgpt_crc16.sv \
	ports/fpga/rtl/bitgpt_slip_rx.sv \
	ports/fpga/rtl/bitgpt_slip_tx.sv \
	ports/fpga/rtl/bitgpt_frame_rx.sv \
	ports/fpga/rtl/bitgpt_frame_tx.sv \
	ports/fpga/rtl/bitgpt_sha256_serial.sv \
	ports/fpga/rtl/bitgpt_model_end_check.sv \
	ports/fpga/rtl/bitgpt_model_end_path.sv \
	ports/fpga/rtl/bitgpt_model_loader.sv \
	ports/fpga/rtl/bitgpt_run_ctrl.sv \
	ports/fpga/rtl/bitgpt_protocol_core.sv \
	ports/fpga/rtl/bitgpt_protocol_device.sv \
	ports/fpga/rtl/bitgpt_protocol_top.sv
F6_PROTO_SIM_SOURCES := $(F6_PROTO_RTL_SOURCES) ports/fpga/sim/bitgpt_protocol_sim_top.sv
F6_PROTO_INCLUDES := -Iports/fpga/rtl -I$(BUILD_DIR)/f2/include -I$(F6_PROTO_INC)
F6_PROTO_LINT_FLAGS := --lint-only --timing -Wall -Wno-DECLFILENAME -Wno-UNUSEDSIGNAL \
	-Wno-UNUSEDPARAM -Wno-SYNCASYNCNET
F6_PROTO_VERILATOR_FLAGS := --cc --exe --build --timing -Wall -Wno-DECLFILENAME \
	-Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM -Wno-SYNCASYNCNET

# the device's identity comes from the tracked pin, never from a literal: the
# F2 gate writes the image header and this rule writes the build id, both from
# ports/fpga/image_identity.json
$(F6_PROTO_INC)/bitgpt_protocol_ids.vh: ports/fpga/image_identity.json | $(F6_DIR)
	mkdir -p $(F6_PROTO_INC)
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -c 'import hashlib,json,sys; d=json.load(open("ports/fpga/image_identity.json")); m="int-bitgpt-protocol/1.0 model=%s image_sha256=%s image_bytes=%d fingerprint=%s clock_hz=%d baud=%d\n" % (d["model_id"], d["image_sha256"], d["image_bytes"], d["fingerprint"], 50000000, 115200); open(sys.argv[1],"w").write("// Generated by the f6-protocol Makefile rules from image_identity.json.\n// build id: the first eight bytes of the SHA-256 over the manifest text\n// %s`define BITGPT_BUILD_ID 64%sh%s\n" % (m, chr(39), hashlib.sha256(m.encode()).hexdigest()[:16]))' $@

f6-protocol-lint: $(F6_PROTO_INC)/bitgpt_protocol_ids.vh
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	verilator $(F6_PROTO_LINT_FLAGS) $(F6_PROTO_INCLUDES) \
		--top-module bitgpt_protocol_sim_top $(F6_PROTO_SIM_SOURCES)
	verilator $(F6_PROTO_LINT_FLAGS) $(F6_PROTO_INCLUDES) \
		--top-module bitgpt_protocol_top $(F6_PROTO_RTL_SOURCES)
	verilator $(F6_PROTO_LINT_FLAGS) $(F6_PROTO_INCLUDES) \
		--top-module bitgpt_run_ctrl ports/fpga/rtl/bitgpt_run_ctrl.sv
	verilator $(F6_PROTO_LINT_FLAGS) $(F6_PROTO_INCLUDES) \
		--top-module bitgpt_model_loader ports/fpga/rtl/bitgpt_sha256_serial.sv \
		ports/fpga/rtl/bitgpt_model_end_check.sv ports/fpga/rtl/bitgpt_model_end_path.sv \
		ports/fpga/rtl/bitgpt_model_loader.sv
	verilator $(F6_PROTO_LINT_FLAGS) $(F6_PROTO_INCLUDES) \
		--top-module bitgpt_protocol_core ports/fpga/rtl/bitgpt_protocol_core.sv

# the acceptance run: the one divisor the transcript was produced at
f6-protocol-sim: f6-protocol-vectors $(F6_PROTO_INC)/bitgpt_protocol_ids.vh
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	rm -rf -- $(F6_PROTO_DIR)/sim
	mkdir -p $(F6_PROTO_DIR)
	verilator $(F6_PROTO_VERILATOR_FLAGS) $(F6_PROTO_INCLUDES) \
		--top-module bitgpt_protocol_sim_top -GCLKS_PER_BIT=$(F6_PROTO_CLKS) \
		--Mdir $(F6_PROTO_DIR)/sim \
		-CFLAGS "-std=c++17 -O2 -fwrapv -DF6_CLKS_PER_BIT=$(F6_PROTO_CLKS)" \
		$(F6_PROTO_SIM_SOURCES) ports/fpga/sim/protocol_tb.cpp
	time $(F6_PROTO_DIR)/sim/Vbitgpt_protocol_sim_top $(F6_DIR)/protocol_vectors.txt

# the development loop: the same transcript at a divisor that is not the
# board's, so the wire timing is exercised but the run is short
f6-protocol-sim-fast: f6-protocol-vectors $(F6_PROTO_INC)/bitgpt_protocol_ids.vh
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	rm -rf -- $(F6_PROTO_DIR)/fast
	mkdir -p $(F6_PROTO_DIR)
	verilator $(F6_PROTO_VERILATOR_FLAGS) $(F6_PROTO_INCLUDES) \
		--top-module bitgpt_protocol_sim_top -GCLKS_PER_BIT=$(F6_PROTO_FAST_CLKS) \
		--Mdir $(F6_PROTO_DIR)/fast \
		-CFLAGS "-std=c++17 -O2 -fwrapv -DF6_CLKS_PER_BIT=$(F6_PROTO_FAST_CLKS)" \
		$(F6_PROTO_SIM_SOURCES) ports/fpga/sim/protocol_tb.cpp
	time $(F6_PROTO_DIR)/fast/Vbitgpt_protocol_sim_top $(F6_DIR)/protocol_vectors.txt

# cell counts only; place-and-route is F7's job
f6-protocol-synth: $(F6_PROTO_INC)/bitgpt_protocol_ids.vh
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	mkdir -p $(F6_PROTO_DIR)
	yosys -p "read_verilog -sv -Iports/fpga/rtl -I$(BUILD_DIR)/f2/include -I$(F6_PROTO_INC) \
		$(F6_PROTO_RTL_SOURCES); synth_ecp5 -top bitgpt_protocol_top; stat" \
		> $(F6_PROTO_DIR)/synth.log 2>&1 || { tail -40 $(F6_PROTO_DIR)/synth.log; exit 1; }
	sed -n '/Printing statistics/,$$p' $(F6_PROTO_DIR)/synth.log
# --- end F6 protocol core (S2) ---

# ---------------------------------------------------------------------------
# F6 board top (S4): the protocol device on the Icepi Zero.
# ---------------------------------------------------------------------------
# bitgpt_protocol_top wrapped in the board's pins, power-on reset, heartbeat and
# LEDs, routed for the LFE5U-25F at 50 MHz with the same tool flags the F2
# gate's ECP5 arm uses, so the numbers are comparable with the other Icepi
# designs.  A successful route is a route of this design on this device, not a
# fit claim for the profile, and the bitstream proves configuration only.
# Development only: every output lands under build/development/f6-dev/icepi.
.PHONY: f6-icepi-lint f6-icepi

F6_ICEPI_DIR := $(BUILD_DIR)/f6-dev/icepi
F6_ICEPI_TOP := bitgpt_protocol_icepi_top
# donor/reset_synchronizer.sv is not in the engine list; the board top needs it
# for the same reason bitgpt_engine_icepi_top does (see f6-engine-lint).
F6_ICEPI_SOURCES := $(F6_PROTO_RTL_SOURCES) \
	ports/fpga/rtl/donor/reset_synchronizer.sv \
	ports/fpga/rtl/bitgpt_protocol_icepi_top.sv

f6-icepi-lint: $(F6_PROTO_INC)/bitgpt_protocol_ids.vh
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	verilator $(F6_PROTO_LINT_FLAGS) $(F6_PROTO_INCLUDES) \
		--top-module $(F6_ICEPI_TOP) $(F6_ICEPI_SOURCES)

# synthesis, place-and-route and pack.  nextpnr and ecppack take the F2 gate's
# ECP5 flags exactly (the nextpnr-ecp5-* and ecppack-* steps of its ECP5 route
# plan in ports/fpga/tools/f2_gate.py), seed 1 like every other board design
# here; a pipeline failure is a target failure.
f6-icepi: SHELL := /bin/bash
f6-icepi: $(F6_PROTO_INC)/bitgpt_protocol_ids.vh
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	mkdir -p $(F6_ICEPI_DIR)
	set -o pipefail; yosys -p "read_verilog -sv -Iports/fpga/rtl \
		-I$(BUILD_DIR)/f2/include -I$(F6_PROTO_INC) $(F6_ICEPI_SOURCES); \
		synth_ecp5 -top $(F6_ICEPI_TOP) -json $(F6_ICEPI_DIR)/top.json; stat" \
		2>&1 | tee $(F6_ICEPI_DIR)/synth.log > /dev/null \
		|| { tail -40 $(F6_ICEPI_DIR)/synth.log; exit 1; }
	set -o pipefail; nextpnr-ecp5 --25k --package CABGA256 --speed 6 \
		--json $(F6_ICEPI_DIR)/top.json --lpf $(ICEPI_LPF) \
		--textcfg $(F6_ICEPI_DIR)/top.cfg --seed 1 \
		--report $(F6_ICEPI_DIR)/route.json \
		2>&1 | tee $(F6_ICEPI_DIR)/pnr.log > /dev/null \
		|| { tail -40 $(F6_ICEPI_DIR)/pnr.log; exit 1; }
	ecppack --compress $(F6_ICEPI_DIR)/top.cfg $(F6_ICEPI_DIR)/$(F6_ICEPI_TOP).bit
	@echo "--- yosys cells (synth_ecp5, not routed counts) ---"
	@sed -n '/^=== $(F6_ICEPI_TOP) ===/,$$p' $(F6_ICEPI_DIR)/synth.log
	@echo "--- nextpnr packed utilisation ---"
	@sed -n '/Logic utilisation before packing/,/Total DFFs/p' $(F6_ICEPI_DIR)/pnr.log
	@sed -n '/Device utilisation:/,/TRELLIS_RAMW/p' $(F6_ICEPI_DIR)/pnr.log
	@echo "--- nextpnr timing after routing, against the LPF's 50 MHz ---"
	@sed -n '/Routing complete/,$$p' $(F6_ICEPI_DIR)/pnr.log \
		| grep -E "Max frequency|Max delay"
	@echo "--- bitstream ---"
	@shasum -a 256 $(F6_ICEPI_DIR)/$(F6_ICEPI_TOP).bit
# --- end F6 board top (S4) ---

f2-icepi-sim:
	rm -rf -- $(F2_ICEPI_DIR)/sim
	verilator --cc --exe --build --timing -Wall -Wno-DECLFILENAME \
		-Wno-UNUSEDSIGNAL -Wno-UNUSEDPARAM -DBITGPT_F2_MEMORY_EBR \
		--top-module bitgpt_f2_blocks_sim_top --Mdir $(F2_ICEPI_DIR)/sim \
		-CFLAGS "-std=c++17 -O2 -fwrapv -I../../../../include" \
		$(F2_ICEPI_SIM_SOURCES) ports/fpga/sim/f2_blocks_tb.cpp
	$(F2_ICEPI_DIR)/sim/Vbitgpt_f2_blocks_sim_top

f2-icepi:
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	mkdir -p $(F2_ICEPI_DIR)
	verilator --lint-only --timing -Wall -Wno-DECLFILENAME -Wno-UNUSEDSIGNAL \
		-Wno-UNUSEDPARAM -Wno-SYNCASYNCNET -DBITGPT_F2_MEMORY_EBR \
		-I$(BUILD_DIR)/f2/include --top-module bitgpt_f2_icepi_top $(F2_ICEPI_SOURCES)
	yosys -q -l $(F2_ICEPI_DIR)/synth.log -p "read_verilog -sv -DBITGPT_F2_MEMORY_EBR \
		-I$(BUILD_DIR)/f2/include $(F2_ICEPI_SOURCES); \
		synth_ecp5 -top bitgpt_f2_icepi_top -json $(F2_ICEPI_DIR)/top.json"
	nextpnr-ecp5 --25k --package CABGA256 --speed 6 --seed 1 --lpf $(ICEPI_LPF) \
		--json $(F2_ICEPI_DIR)/top.json --textcfg $(F2_ICEPI_DIR)/top.cfg \
		-q -l $(F2_ICEPI_DIR)/pnr.log
	ecppack --compress $(F2_ICEPI_DIR)/top.cfg $(F2_ICEPI_DIR)/bitgpt_f2_icepi.bit
	@grep -E "TRELLIS_COMB:|TRELLIS_FF:|DP16KD:|MULT18X18D:|Max frequency" \
		$(F2_ICEPI_DIR)/pnr.log | tail -5

f2-icepi-load:
	openFPGALoader -b icepi-zero $(F2_ICEPI_DIR)/bitgpt_f2_icepi.bit

# Icepi Zero (LFE5U-25F) board test: the SHA-256 hashes the model image out
# of on-chip ROM and the MODEL_END comparator judges it; the verdict leaves on
# the UART.  The simulation is also run and pinned by the F2 gate's MODEL_END
# arm; synthesis for the ECP5 is development only.  sha256-icepi-load is a
# volatile SRAM load (never -f, which would overwrite the board's flash) and
# touches the board, so it runs only with the maintainer's approval.
SHA256_ICEPI_DIR := $(BUILD_DIR)/sha256_icepi
ICEPI_LPF := ports/fpga/constraints/icepi-zero.lpf
ICEPI_SOURCES := ports/fpga/rtl/donor/reset_synchronizer.sv \
	ports/fpga/rtl/bitgpt_sha256_serial.sv \
	ports/fpga/rtl/bitgpt_model_end_check.sv \
	ports/fpga/rtl/bitgpt_uart_tx.sv \
	ports/fpga/rtl/bitgpt_sha256_icepi_top.sv

sha256-icepi-hex: image
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	mkdir -p $(SHA256_ICEPI_DIR)
	$(PYTHON) ports/fpga/tools/image_hex.py $(FPGA_DIR)/model_image.bin \
		ports/fpga/image_identity.json $(SHA256_ICEPI_DIR)/model_image.hex

sha256-icepi-sim: sha256-icepi-hex
	rm -rf -- $(SHA256_ICEPI_DIR)/sim
	verilator --cc --exe --build -Wall -Wno-DECLFILENAME -Wno-SYNCASYNCNET -O2 \
		-Iports/fpga/rtl -I$(BUILD_DIR)/f2/include --Mdir $(SHA256_ICEPI_DIR)/sim \
		--top-module bitgpt_sha256_icepi_top -GREPEAT_LOG2=12 -GHEARTBEAT_BIT=10 \
		$(ICEPI_SOURCES) ports/fpga/sim/sha256_icepi_tb.cpp -o sha256_icepi_tb
	$(SHA256_ICEPI_DIR)/sim/sha256_icepi_tb \
		$$($(PYTHON) -c 'import json; print(json.load(open("ports/fpga/image_identity.json"))["image_sha256"])') 434 3

sha256-icepi: sha256-icepi-hex
	verilator --lint-only -Wall -Wno-DECLFILENAME -Wno-SYNCASYNCNET \
		-Iports/fpga/rtl -I$(BUILD_DIR)/f2/include \
		--top-module bitgpt_sha256_icepi_top $(ICEPI_SOURCES)
	yosys -q -l $(SHA256_ICEPI_DIR)/synth.log -p "read_verilog -sv -Iports/fpga/rtl \
		-I$(BUILD_DIR)/f2/include $(ICEPI_SOURCES); \
		synth_ecp5 -top bitgpt_sha256_icepi_top -json $(SHA256_ICEPI_DIR)/top.json"
	nextpnr-ecp5 --25k --package CABGA256 --speed 6 --seed 1 --lpf $(ICEPI_LPF) \
		--json $(SHA256_ICEPI_DIR)/top.json --textcfg $(SHA256_ICEPI_DIR)/top.cfg \
		-q -l $(SHA256_ICEPI_DIR)/pnr.log
	ecppack --compress $(SHA256_ICEPI_DIR)/top.cfg $(SHA256_ICEPI_DIR)/bitgpt_sha256_icepi.bit
	@grep -E "TRELLIS_COMB:|TRELLIS_FF:|DP16KD:|MULT18X18D:|Max frequency" \
		$(SHA256_ICEPI_DIR)/pnr.log | tail -5

sha256-icepi-load:
	openFPGALoader -b icepi-zero $(SHA256_ICEPI_DIR)/bitgpt_sha256_icepi.bit

sha256-icepi-check:
	$(require-icepi-port)
	$(PYTHON) ports/fpga/tools/icepi_uart_check.py --port $(ICEPI_PORT) \
		--identity ports/fpga/image_identity.json --lines 3

# Hardware fault injection: the same top with one image byte corrupted. The
# RTL reads its ROM from $(SHA256_ICEPI_DIR)/model_image.hex, so the fault hex
# is swapped in for the synthesis step only and the pristine hex is written
# back (fail-closed against image_identity.json) before place-and-route.
# Recording lives in fault.json; sha256-icepi-fault-check judges the board
# against it. Loads are SRAM only and need the maintainer's approval.
ICEPI_FAULT_DIR := $(BUILD_DIR)/sha256_icepi_fault
FAULT_OFFSET ?= 1000
FAULT_XOR ?= 0x80

sha256-icepi-fault: sha256-icepi-hex
	mkdir -p $(ICEPI_FAULT_DIR)
	$(PYTHON) ports/fpga/tools/image_fault_hex.py $(FPGA_DIR)/model_image.bin \
		ports/fpga/image_identity.json $(FAULT_OFFSET) $(FAULT_XOR) \
		$(ICEPI_FAULT_DIR)/model_image.hex $(ICEPI_FAULT_DIR)/fault.json
	cp $(ICEPI_FAULT_DIR)/model_image.hex $(SHA256_ICEPI_DIR)/model_image.hex
	yosys -q -l $(ICEPI_FAULT_DIR)/synth.log -p "read_verilog -sv -Iports/fpga/rtl \
		-I$(BUILD_DIR)/f2/include $(ICEPI_SOURCES); \
		synth_ecp5 -top bitgpt_sha256_icepi_top -json $(ICEPI_FAULT_DIR)/top.json"; \
		rc=$$?; $(PYTHON) ports/fpga/tools/image_hex.py $(FPGA_DIR)/model_image.bin \
		ports/fpga/image_identity.json $(SHA256_ICEPI_DIR)/model_image.hex; exit $$rc
	nextpnr-ecp5 --25k --package CABGA256 --speed 6 --seed 1 --lpf $(ICEPI_LPF) \
		--json $(ICEPI_FAULT_DIR)/top.json --textcfg $(ICEPI_FAULT_DIR)/top.cfg \
		-q -l $(ICEPI_FAULT_DIR)/pnr.log
	ecppack --compress $(ICEPI_FAULT_DIR)/top.cfg $(ICEPI_FAULT_DIR)/bitgpt_sha256_icepi.bit
	@grep -E "TRELLIS_COMB:|DP16KD:|Max frequency" $(ICEPI_FAULT_DIR)/pnr.log | tail -3

sha256-icepi-fault-load:
	openFPGALoader -b icepi-zero $(ICEPI_FAULT_DIR)/bitgpt_sha256_icepi.bit

sha256-icepi-fault-check:
	$(require-icepi-port)
	$(PYTHON) ports/fpga/tools/icepi_uart_check.py --port $(ICEPI_PORT) \
		--expect $(ICEPI_FAULT_DIR)/fault.json --lines 3

# Second Icepi Zero test: the MODEL_END path driven from the host over the
# UART (work item T3.4).  The host tool writes to the board, so the -load
# and -check targets run only with the maintainer's approval.  The RTL
# reads its ROM from $(MODEL_END_ICEPI_DIR)/model_image.hex; Verilator reads that
# file when the simulation starts, so the fault variants of the simulation
# swap the hex at that path and restore the pristine one (fail-closed) after.
MODEL_END_ICEPI_DIR := $(BUILD_DIR)/model_end_icepi
MODEL_END_ICEPI_SOURCES := ports/fpga/rtl/donor/reset_synchronizer.sv \
	ports/fpga/rtl/bitgpt_sha256_serial.sv \
	ports/fpga/rtl/bitgpt_model_end_check.sv \
	ports/fpga/rtl/bitgpt_model_end_path.sv \
	ports/fpga/rtl/bitgpt_uart_rx.sv \
	ports/fpga/rtl/bitgpt_uart_tx.sv \
	ports/fpga/rtl/bitgpt_model_end_icepi_top.sv
MODEL_END_ICEPI_HEX := $(MODEL_END_ICEPI_DIR)/model_image.hex
MODEL_END_ICEPI_RESTORE := $(PYTHON) ports/fpga/tools/image_hex.py $(FPGA_DIR)/model_image.bin \
	ports/fpga/image_identity.json $(MODEL_END_ICEPI_HEX)

model-end-icepi-hex: image
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) ports/fpga/tools/f2_gate.py header
	mkdir -p $(MODEL_END_ICEPI_DIR)
	$(MODEL_END_ICEPI_RESTORE)

model-end-icepi-sim: model-end-icepi-hex
	rm -rf -- $(MODEL_END_ICEPI_DIR)/sim
	verilator --cc --exe --build -Wall -Wno-DECLFILENAME -Wno-SYNCASYNCNET -O2 \
		-Iports/fpga/rtl -I$(BUILD_DIR)/f2/include --Mdir $(MODEL_END_ICEPI_DIR)/sim \
		--top-module bitgpt_model_end_icepi_top -GHEARTBEAT_BIT=10 -GIDLE_LOG2=16 \
		$(MODEL_END_ICEPI_SOURCES) ports/fpga/sim/model_end_icepi_tb.cpp -o model_end_icepi_tb
	$(MODEL_END_ICEPI_DIR)/sim/model_end_icepi_tb $(FPGA_DIR)/model_image.bin 434
	mkdir -p $(MODEL_END_ICEPI_DIR)/fault
	$(PYTHON) ports/fpga/tools/image_fault_hex.py $(FPGA_DIR)/model_image.bin \
		ports/fpga/image_identity.json 1000 0x80 $(MODEL_END_ICEPI_HEX) \
		$(MODEL_END_ICEPI_DIR)/fault/sim_body.json
	$(MODEL_END_ICEPI_DIR)/sim/model_end_icepi_tb $(FPGA_DIR)/model_image.bin 434 1000 0x80; \
		rc=$$?; $(MODEL_END_ICEPI_RESTORE); [ $$rc -eq 0 ]
	$(PYTHON) ports/fpga/tools/image_fault_hex.py $(FPGA_DIR)/model_image.bin \
		ports/fpga/image_identity.json 100 0x01 $(MODEL_END_ICEPI_HEX) \
		$(MODEL_END_ICEPI_DIR)/fault/sim_fingerprint.json
	$(MODEL_END_ICEPI_DIR)/sim/model_end_icepi_tb $(FPGA_DIR)/model_image.bin 434 100 0x01; \
		rc=$$?; $(MODEL_END_ICEPI_RESTORE); [ $$rc -eq 0 ]

model-end-icepi: model-end-icepi-hex
	verilator --lint-only -Wall -Wno-DECLFILENAME -Wno-SYNCASYNCNET \
		-Iports/fpga/rtl -I$(BUILD_DIR)/f2/include \
		--top-module bitgpt_model_end_icepi_top $(MODEL_END_ICEPI_SOURCES)
	yosys -q -l $(MODEL_END_ICEPI_DIR)/synth.log -p "read_verilog -sv -Iports/fpga/rtl \
		-I$(BUILD_DIR)/f2/include $(MODEL_END_ICEPI_SOURCES); \
		synth_ecp5 -top bitgpt_model_end_icepi_top -json $(MODEL_END_ICEPI_DIR)/top.json"
	nextpnr-ecp5 --25k --package CABGA256 --speed 6 --seed 1 --lpf $(ICEPI_LPF) \
		--json $(MODEL_END_ICEPI_DIR)/top.json --textcfg $(MODEL_END_ICEPI_DIR)/top.cfg \
		-q -l $(MODEL_END_ICEPI_DIR)/pnr.log
	ecppack --compress $(MODEL_END_ICEPI_DIR)/top.cfg $(MODEL_END_ICEPI_DIR)/bitgpt_model_end_icepi.bit
	@grep -E "TRELLIS_COMB:|TRELLIS_FF:|DP16KD:|MULT18X18D:|Max frequency" \
		$(MODEL_END_ICEPI_DIR)/pnr.log | tail -5

model-end-icepi-load:
	openFPGALoader -b icepi-zero $(MODEL_END_ICEPI_DIR)/bitgpt_model_end_icepi.bit

model-end-icepi-check:
	$(require-icepi-port)
	$(PYTHON) ports/fpga/tools/model_end_host.py --port $(ICEPI_PORT) \
		--image $(FPGA_DIR)/model_image.bin --identity ports/fpga/image_identity.json

# The same top with one image byte corrupted in the ROM, for checks 3 and 5
# from the host side; FAULT_OFFSET and FAULT_XOR as for sha256-icepi-fault.
MODEL_END_ICEPI_FAULT_DIR := $(BUILD_DIR)/model_end_icepi_fault

model-end-icepi-fault: model-end-icepi-hex
	mkdir -p $(MODEL_END_ICEPI_FAULT_DIR)
	$(PYTHON) ports/fpga/tools/image_fault_hex.py $(FPGA_DIR)/model_image.bin \
		ports/fpga/image_identity.json $(FAULT_OFFSET) $(FAULT_XOR) \
		$(MODEL_END_ICEPI_FAULT_DIR)/model_image.hex $(MODEL_END_ICEPI_FAULT_DIR)/fault.json
	cp $(MODEL_END_ICEPI_FAULT_DIR)/model_image.hex $(MODEL_END_ICEPI_HEX)
	yosys -q -l $(MODEL_END_ICEPI_FAULT_DIR)/synth.log -p "read_verilog -sv -Iports/fpga/rtl \
		-I$(BUILD_DIR)/f2/include $(MODEL_END_ICEPI_SOURCES); \
		synth_ecp5 -top bitgpt_model_end_icepi_top -json $(MODEL_END_ICEPI_FAULT_DIR)/top.json"; \
		rc=$$?; $(MODEL_END_ICEPI_RESTORE); exit $$rc
	nextpnr-ecp5 --25k --package CABGA256 --speed 6 --seed 1 --lpf $(ICEPI_LPF) \
		--json $(MODEL_END_ICEPI_FAULT_DIR)/top.json --textcfg $(MODEL_END_ICEPI_FAULT_DIR)/top.cfg \
		-q -l $(MODEL_END_ICEPI_FAULT_DIR)/pnr.log
	ecppack --compress $(MODEL_END_ICEPI_FAULT_DIR)/top.cfg $(MODEL_END_ICEPI_FAULT_DIR)/bitgpt_model_end_icepi.bit
	@grep -E "TRELLIS_COMB:|DP16KD:|Max frequency" $(MODEL_END_ICEPI_FAULT_DIR)/pnr.log | tail -3

model-end-icepi-fault-load:
	openFPGALoader -b icepi-zero $(MODEL_END_ICEPI_FAULT_DIR)/bitgpt_model_end_icepi.bit

model-end-icepi-fault-check:
	$(require-icepi-port)
	$(PYTHON) ports/fpga/tools/model_end_host.py --port $(ICEPI_PORT) \
		--image $(FPGA_DIR)/model_image.bin --identity ports/fpga/image_identity.json \
		--expect $(MODEL_END_ICEPI_FAULT_DIR)/fault.json

clean:
	rm -rf -- $(BUILD_DIR)
