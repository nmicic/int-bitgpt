// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none
`include "bitgpt_image_identity.vh"

// First board test for the Icepi Zero (LFE5U-25F, 50 MHz).  The serialized
// SHA-256 hashes the packed model image out of an on-chip ROM initialised from
// build/development/sha256_icepi/model_image.hex, the MODEL_END comparator
// judges the digest against the tracked identity, and one text line per run
// leaves on the FT231X UART (115200 8N1), then the run repeats after 2^REPEAT_LOG2
// cycles:
//
//   <64 hex digits of the digest> <P|F> <flags> CR LF
//
// where flags is one hex digit {err_image_length, err_image_identity,
// err_fingerprint, err_image_hash}.  Checks 1-3 use data lifted from the
// streamed image (declared length at offset 12, fingerprint at offset 96) and
// the count of bytes hashed.  Check 4 has no host in this test, so the pinned
// digest stands in for the MODEL_BEGIN declaration; check 5 is the comparator's
// own constant.  LEDs, active-high on this board: 0 heartbeat, 1 core busy,
// 2 last verdict PASS, 3 last verdict FAIL, 4 UART line in flight.  Reset is
// the configuration init state, so no button polarity is assumed. The ECP5
// gate checks this board-test design independently of the inference top.
module bitgpt_sha256_icepi_top #(
    parameter int unsigned CLKS_PER_BIT  = 434,  // 50 MHz / 115200
    parameter int unsigned REPEAT_LOG2   = 26,   // 1.34 s between runs at 50 MHz
    parameter int unsigned HEARTBEAT_BIT = 25    // led[0] period 1.34 s
) (
    input  wire       clk,     // 50 MHz, ball M1
    output wire       usb_tx,  // FPGA transmits to the FT231X, ball K15
    output wire [4:0] led
);

    localparam int unsigned   IMAGE_BYTES = `BITGPT_IMAGE_BYTES;
    localparam logic [255:0]  PINNED_IMAGE_SHA256 = `BITGPT_IMAGE_SHA256;
    localparam logic [14:0]   END_ADDR = 15'(IMAGE_BYTES);
    localparam logic [6:0]    LAST_CHAR = 7'd69;   // 64 hex, space, verdict, space, flags, CR, LF

    // ------------------------------------------------------------------
    // Reset from the configuration init state.
    // ------------------------------------------------------------------
    // The initial block is the configuration init value (yosys maps it to the
    // flop init); a plain always block because IEEE 1800 9.2.2.4 forbids a
    // second writer for always_ff variables.
    logic [7:0] por;
    initial por = 8'd0;
    always @(posedge clk) begin
        if (!por[7])
            por <= por + 8'd1;
    end

    wire rst_n;
    reset_synchronizer reset_sync (
        .clk(clk),
        .reset_n_async(por[7]),
        .reset_n_sync(rst_n)
    );

    // ------------------------------------------------------------------
    // Sequencer.
    // ------------------------------------------------------------------
    typedef enum logic [2:0] {F_START, F_RUN, F_FINISH, F_REPORT, F_WAIT} fstate_t;
    fstate_t fstate;

    logic                 start;
    logic                 finish;
    logic                 have;
    logic [14:0]          addr;
    logic [7:0]           rom_q;
    logic [31:0]          received;
    logic [31:0]          declared_length;
    logic [63:0]          image_fingerprint;
    logic [6:0]           idx;
    logic [REPEAT_LOG2:0] wait_cnt;

    wire        in_ready;
    wire        core_busy;
    wire        core_done;
    wire        digest_valid;
    wire [31:0] digest_word;
    wire        core_host_ready;
    wire [31:0] core_host_word;
    wire        tx_ready;
    logic [7:0] tx_data;

    wire in_valid  = have;
    wire accepted  = in_valid && in_ready;
    wire tx_valid  = (fstate == F_REPORT);
    wire tx_accept = tx_valid && tx_ready;
    wire fetch     = (fstate == F_RUN) && !have && (addr != END_ADDR);

    // The image ROM: a registered read with no reset, so it maps to block RAM.
    logic [7:0] image_rom [0:IMAGE_BYTES-1];
    // The Makefile flows write the pristine or a fault-injected image at the
    // default path; the F2 gate points the macro at its own build directory.
`ifndef BITGPT_ROM_HEX
`define BITGPT_ROM_HEX "build/development/sha256_icepi/model_image.hex"
`endif
    initial $readmemh(`BITGPT_ROM_HEX, image_rom);
    always_ff @(posedge clk) begin
        if (fetch)
            rom_q <= image_rom[addr];
    end

    wire        cmp_done;
    wire        cmp_busy;
    wire        cmp_pass;
    wire [2:0]  cmp_word_index;
    wire [3:0]  cmp_flags;
    logic       verdict_seen;
    logic       verdict_pass;
    logic       verdict_fail;
    logic [3:0] verdict_flags;
    logic [255:0] digest;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            fstate            <= F_START;
            start             <= 1'b0;
            finish            <= 1'b0;
            have              <= 1'b0;
            addr              <= 15'd0;
            received          <= 32'd0;
            declared_length   <= 32'd0;
            image_fingerprint <= 64'd0;
            idx               <= 7'd0;
            wait_cnt          <= '0;
        end else begin
            start <= 1'b0;
            case (fstate)
                F_START: begin
                    start    <= 1'b1;
                    finish   <= 1'b0;
                    have     <= 1'b0;
                    addr     <= 15'd0;
                    received <= 32'd0;
                    idx      <= 7'd0;
                    wait_cnt <= '0;
                    fstate   <= F_RUN;
                end
                F_RUN: begin
                    if (fetch) begin
                        have <= 1'b1;
                        addr <= addr + 15'd1;
                    end else if (accepted) begin
                        have     <= 1'b0;
                        received <= received + 32'd1;
                        if (received >= 32'd12 && received <= 32'd15)
                            declared_length <= {declared_length[23:0], rom_q};
                        if (received >= 32'd96 && received <= 32'd103)
                            image_fingerprint <= {image_fingerprint[55:0], rom_q};
                    end
                    if (!have && addr == END_ADDR) begin
                        finish <= 1'b1;
                        fstate <= F_FINISH;
                    end
                end
                F_FINISH: begin
                    if (core_done && verdict_seen) begin
                        idx    <= 7'd0;
                        fstate <= F_REPORT;
                    end
                end
                F_REPORT: begin
                    if (tx_accept) begin
                        if (idx == LAST_CHAR) begin
                            wait_cnt <= '0;
                            fstate   <= F_WAIT;
                        end else begin
                            idx <= idx + 7'd1;
                        end
                    end
                end
                F_WAIT: begin
                    wait_cnt <= wait_cnt + {{REPEAT_LOG2{1'b0}}, 1'b1};
                    if (wait_cnt[REPEAT_LOG2])
                        fstate <= F_START;
                end
                default: fstate <= F_START;
            endcase
        end
    end

    // Digest capture (H0 first, so it ends in the top word) and the verdict.
    // While the line is sent, the digest shifts out a nibble per hex character
    // so no 64:1 mux is needed.
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            digest        <= 256'd0;
            verdict_seen  <= 1'b0;
            verdict_pass  <= 1'b0;
            verdict_fail  <= 1'b0;
            verdict_flags <= 4'd0;
        end else begin
            if (fstate == F_START)
                verdict_seen <= 1'b0;
            if (digest_valid)
                digest <= {digest[223:0], digest_word};
            else if (tx_accept && idx < 7'd64)
                digest <= {digest[251:0], 4'd0};
            if (cmp_done) begin
                verdict_seen  <= 1'b1;
                verdict_pass  <= cmp_pass;
                verdict_fail  <= |cmp_flags;
                verdict_flags <= cmp_flags;
            end
        end
    end

    bitgpt_sha256_serial core (
        .clk(clk),
        .rst_n(rst_n),
        .start(start),
        .in_valid(in_valid),
        .in_byte(rom_q),
        .in_ready(in_ready),
        .finish(finish),
        .host_valid(1'b0),
        .host_byte(8'd0),
        .host_ready(core_host_ready),
        .busy(core_busy),
        .digest_valid(digest_valid),
        .digest_word(digest_word),
        .host_word(core_host_word),
        .done(core_done)
    );

    // No host in this test: the pinned digest plays the MODEL_BEGIN declaration.
    logic [31:0] host_word;
    always_comb begin
        case (cmp_word_index)
            3'd0: host_word = PINNED_IMAGE_SHA256[255:224];
            3'd1: host_word = PINNED_IMAGE_SHA256[223:192];
            3'd2: host_word = PINNED_IMAGE_SHA256[191:160];
            3'd3: host_word = PINNED_IMAGE_SHA256[159:128];
            3'd4: host_word = PINNED_IMAGE_SHA256[127:96];
            3'd5: host_word = PINNED_IMAGE_SHA256[95:64];
            3'd6: host_word = PINNED_IMAGE_SHA256[63:32];
            default: host_word = PINNED_IMAGE_SHA256[31:0];
        endcase
    end

    bitgpt_model_end_check cmp (
        .clk(clk),
        .rst_n(rst_n),
        .received_length(received),
        .declared_length(declared_length),
        .image_fingerprint(image_fingerprint),
        .start(start),
        .computed_word(digest_word),
        .computed_valid(digest_valid),
        .host_word(host_word),
        .word_index(cmp_word_index),
        .busy(cmp_busy),
        .done(cmp_done),
        .pass(cmp_pass),
        .err_image_length(cmp_flags[3]),
        .err_image_identity(cmp_flags[2]),
        .err_fingerprint(cmp_flags[1]),
        .err_image_hash(cmp_flags[0])
    );

    wire unused_ok = &{1'b0, cmp_busy, core_host_ready, core_host_word};

    // ------------------------------------------------------------------
    // The text line.
    // ------------------------------------------------------------------
    function automatic logic [7:0] hex_char(input logic [3:0] n);
        hex_char = (n < 4'd10) ? (8'h30 + {4'd0, n}) : (8'h57 + {4'd0, n});
    endfunction

    always_comb begin
        if (idx < 7'd64) begin
            tx_data = hex_char(digest[255:252]);
        end else begin
            case (idx)
                7'd64:   tx_data = 8'h20;
                7'd65:   tx_data = verdict_pass ? 8'h50 : 8'h46;   // 'P' / 'F'
                7'd66:   tx_data = 8'h20;
                7'd67:   tx_data = hex_char(verdict_flags);
                7'd68:   tx_data = 8'h0d;
                default: tx_data = 8'h0a;
            endcase
        end
    end

    bitgpt_uart_tx #(.CLKS_PER_BIT(CLKS_PER_BIT)) uart (
        .clk(clk),
        .rst_n(rst_n),
        .tx_valid(tx_valid),
        .tx_data(tx_data),
        .tx_ready(tx_ready),
        .tx(usb_tx)
    );

    // ------------------------------------------------------------------
    // LEDs.
    // ------------------------------------------------------------------
    logic [HEARTBEAT_BIT:0] heartbeat;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n)
            heartbeat <= '0;
        else
            heartbeat <= heartbeat + {{HEARTBEAT_BIT{1'b0}}, 1'b1};
    end

    assign led = {fstate == F_REPORT, verdict_fail, verdict_pass, core_busy,
                  heartbeat[HEARTBEAT_BIT]};

endmodule

`default_nettype wire
