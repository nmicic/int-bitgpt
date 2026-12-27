// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none
`include "bitgpt_image_identity.vh"

// Second Icepi Zero test (LFE5U-25F, 50 MHz): the MODEL_END path driven from
// the host.  The host sends the MODEL_BEGIN payload of PROTOCOL.md section 7 as
// 36 raw bytes on the FT231X UART (115200 8N1): the image length (4, big
// endian) then its SHA-256 (32).  The device then streams the packed model
// image out of an on-chip ROM initialised from
// build/development/model_end_icepi/model_image.hex, for min(declared length,
// ROM length) bytes, marks MODEL_END, and answers with one line:
//
//   <64 hex digits of the computed digest> <P|F> <flags> CR LF
//
// where flags is one hex digit {err_image_length, err_image_identity,
// err_fingerprint, err_image_hash}.  A declared length above the ROM's fails
// check 1, one below it check 2, a wrong digest check 4; check 3 and the
// digest-based check 5 need a corrupted ROM (the fault hex).  A header that
// stalls for 2^IDLE_LOG2 cycles is discarded.  Bytes that arrive while the
// reply is in flight are dropped: the link is request then response.  LEDs,
// active-high on this board: 0 heartbeat, 1 loading or finishing, 2 last
// verdict PASS, 3 last verdict FAIL, 4 UART line in flight.  Reset is the
// configuration init state.  The simulation on the pristine ROM is pinned by
// the F2 gate's MODEL_END arm; the ECP5 route is not.  BOARD.md records the
// board status (not yet loaded: the host tool writes to the UART).
module bitgpt_model_end_icepi_top #(
    parameter int unsigned CLKS_PER_BIT  = 434,  // 50 MHz / 115200
    parameter int unsigned HEARTBEAT_BIT = 25,   // led[0] period 1.34 s
    parameter int unsigned IDLE_LOG2     = 26    // header idle timeout, 1.34 s
) (
    input  wire       clk,     // 50 MHz, ball M1
    input  wire       usb_rx,  // the FT231X transmits to the FPGA, ball K16
    output wire       usb_tx,  // the FPGA transmits to the FT231X, ball K15
    output wire [4:0] led
);

    localparam int unsigned  IMAGE_BYTES = `BITGPT_IMAGE_BYTES;
    localparam logic [6:0]   LAST_CHAR   = 7'd69;   // 64 hex, space, verdict, space, flags, CR, LF

    // ------------------------------------------------------------------
    // Reset from the configuration init state (see bitgpt_sha256_icepi_top).
    // ------------------------------------------------------------------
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
    // UART receiver and the one-byte holding register in front of the path.
    // ------------------------------------------------------------------
    wire       rx_valid;
    wire [7:0] rx_data;
    wire       rx_frame_err;

    bitgpt_uart_rx #(.CLKS_PER_BIT(CLKS_PER_BIT)) uart_rx (
        .clk(clk),
        .rst_n(rst_n),
        .rx(usb_rx),
        .rx_valid(rx_valid),
        .rx_data(rx_data),
        .rx_frame_err(rx_frame_err)
    );

    typedef enum logic { T_RUN, T_REPORT } tstate_t;
    tstate_t tstate;

    logic        pend_valid;
    logic [7:0]  pend_data;
    wire         path_idle, path_in_header, path_loading, path_finishing;
    wire [31:0]  declared_length;
    wire [31:0]  received_length;
    wire         byte_ready;
    wire         hdr_phase  = path_idle || path_in_header;
    wire         hdr_valid  = pend_valid && hdr_phase && (tstate == T_RUN);
    wire         hdr_take   = hdr_valid && byte_ready;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            pend_valid <= 1'b0;
            pend_data  <= 8'd0;
        end else if (rx_valid) begin
            // A byte still waiting is overwritten; the path stalls the header
            // for single cycles only, so that is a host that did not wait.
            pend_valid <= 1'b1;
            pend_data  <= rx_data;
        end else if (hdr_take) begin
            pend_valid <= 1'b0;
        end
    end

    // Header idle timeout: a partial header with no byte for 2^IDLE_LOG2 cycles.
    logic [IDLE_LOG2:0] idle_cnt;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n)
            idle_cnt <= '0;
        else if (!path_in_header || hdr_take)
            idle_cnt <= '0;
        else
            idle_cnt <= idle_cnt + {{IDLE_LOG2{1'b0}}, 1'b1};
    end
    wire abort_run = idle_cnt[IDLE_LOG2];

    // ------------------------------------------------------------------
    // The image ROM, streamed while the path is loading.
    // ------------------------------------------------------------------
    logic        have;
    logic [14:0] addr;
    logic [7:0]  rom_q;
    logic        ended;
    logic        end_pulse;

    // min(declared length, ROM length): a declaration above the ROM's length
    // is answered with the whole ROM, so check 1 reports it.
    wire        over       = declared_length > 32'(IMAGE_BYTES);
    wire [14:0] stream_len = over ? 15'(IMAGE_BYTES) : declared_length[14:0];
    wire        fetch      = path_loading && !have && !ended && (addr != stream_len);
    wire        in_valid   = path_loading && have;
    wire        accepted   = in_valid && byte_ready;

    logic [7:0] image_rom [0:IMAGE_BYTES-1];
    // The Makefile flows write the pristine or a fault-injected image at the
    // default path; the F2 gate points the macro at its own build directory.
`ifndef BITGPT_ROM_HEX
`define BITGPT_ROM_HEX "build/development/model_end_icepi/model_image.hex"
`endif
    initial $readmemh(`BITGPT_ROM_HEX, image_rom);
    always_ff @(posedge clk) begin
        if (fetch)
            rom_q <= image_rom[addr];
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            have      <= 1'b0;
            addr      <= 15'd0;
            ended     <= 1'b0;
            end_pulse <= 1'b0;
        end else begin
            end_pulse <= 1'b0;
            if (!path_loading) begin
                have  <= 1'b0;
                addr  <= 15'd0;
                ended <= 1'b0;
            end else if (fetch) begin
                have <= 1'b1;
                addr <= addr + 15'd1;
            end else if (accepted) begin
                have <= 1'b0;
            end else if (!have && !ended && addr == stream_len) begin
                end_pulse <= 1'b1;
                ended     <= 1'b1;
            end
        end
    end

    // ------------------------------------------------------------------
    // The path.
    // ------------------------------------------------------------------
    wire        digest_valid;
    wire [31:0] digest_word;
    wire        verdict_valid;
    wire        path_verdict_pass;
    wire [3:0]  path_verdict_flags;

    bitgpt_model_end_path path (
        .clk(clk),
        .rst_n(rst_n),
        .byte_valid(hdr_phase ? hdr_valid : in_valid),
        .byte_data(hdr_phase ? pend_data : rom_q),
        .byte_ready(byte_ready),
        .end_pulse(end_pulse),
        .abort_run(abort_run),
        .idle(path_idle),
        .in_header(path_in_header),
        .loading(path_loading),
        .finishing(path_finishing),
        .declared_length(declared_length),
        .received_length(received_length),
        .digest_valid(digest_valid),
        .digest_word(digest_word),
        .verdict_valid(verdict_valid),
        .verdict_pass(path_verdict_pass),
        .verdict_flags(path_verdict_flags)
    );

    wire unused_ok = &{1'b0, received_length, rx_frame_err};

    // ------------------------------------------------------------------
    // Verdict, digest and the text line (as in bitgpt_sha256_icepi_top).
    // ------------------------------------------------------------------
    logic [6:0]   idx;
    logic         verdict_pass;
    logic         verdict_fail;
    logic [3:0]   verdict_flags;
    logic [255:0] digest;
    wire          tx_ready;
    logic [7:0]   tx_data;
    wire          tx_valid  = (tstate == T_REPORT);
    wire          tx_accept = tx_valid && tx_ready;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            tstate        <= T_RUN;
            idx           <= 7'd0;
            verdict_pass  <= 1'b0;
            verdict_fail  <= 1'b0;
            verdict_flags <= 4'd0;
            digest        <= 256'd0;
        end else begin
            if (digest_valid)
                digest <= {digest[223:0], digest_word};
            else if (tx_accept && idx < 7'd64)
                digest <= {digest[251:0], 4'd0};
            case (tstate)
                T_RUN: begin
                    if (verdict_valid) begin
                        verdict_pass  <= path_verdict_pass;
                        verdict_fail  <= |path_verdict_flags;
                        verdict_flags <= path_verdict_flags;
                        idx           <= 7'd0;
                        tstate        <= T_REPORT;
                    end
                end
                T_REPORT: begin
                    if (tx_accept) begin
                        if (idx == LAST_CHAR)
                            tstate <= T_RUN;
                        else
                            idx <= idx + 7'd1;
                    end
                end
                default: tstate <= T_RUN;
            endcase
        end
    end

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

    bitgpt_uart_tx #(.CLKS_PER_BIT(CLKS_PER_BIT)) uart_tx (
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

    assign led = {tstate == T_REPORT, verdict_fail, verdict_pass,
                  path_loading || path_finishing, heartbeat[HEARTBEAT_BIT]};

endmodule

`default_nettype wire
