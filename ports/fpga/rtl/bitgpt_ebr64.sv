// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// EBR-backed sibling of bitgpt_spram64 for parts without SPRAM (the Icepi
// Zero's ECP5). Same request/response contract: one
// shared address, one outstanding request, a read response the cycle after
// its request, one 64-bit word per cycle back to back, and no response for
// writes.  It backs only the MEMORY.md footprint, WORDS x 64 (default 5,120
// words = 40,960 bytes; the six regions use 4,702), not the SPRAM gang's
// 16,384, and keeps the contract's 14-bit address so the caller cannot tell
// the adapters apart.  A request at or above WORDS is a bounds fault: the
// write is dropped, the read answers zero, and `fault` is raised with the
// response (held while the response is stalled) or, for a write, for the one
// cycle after the request.
//
// Byte masks: the array is written by byte lane, so synth_ecp5 maps it to
// DP16KD blocks in a byte-enabled mode (20 blocks for 5,120 x 64, four wide
// by five deep) rather than to a read-modify-write.  The storage is not
// initialised; no power-up assumption is made, exactly as for the SPRAM.
module bitgpt_ebr64 #(
    parameter integer WORDS = 5120
) (
    input  wire         clk,
    input  wire         rst_n,
    input  wire         req_valid,
    output logic        req_ready,
    input  wire         req_write,
    input  wire [13:0]  req_address,
    input  wire [63:0]  req_write_data,
    input  wire [7:0]   req_write_mask,
    output logic        rsp_valid,
    input  wire         rsp_ready,
    output wire [63:0]  rsp_read_data,
    output logic        fault
);

    localparam integer ADDRESS_BITS = $clog2(WORDS);

    wire request_transfer = req_valid && req_ready;
    // Fifteen bits, so a WORDS of 16,384 would still compare correctly.
    wire in_range = {1'b0, req_address} < 15'(WORDS);
    wire [ADDRESS_BITS-1:0] index = req_address[ADDRESS_BITS-1:0];

    // Same acceptance rule as bitgpt_spram64: a new request is taken whenever
    // the outstanding response is being consumed.
    always_comb begin
        req_ready = !rsp_valid || rsp_ready;
    end

    (* ram_style = "block", no_rw_check *)
    logic [63:0] storage [0:WORDS-1];
    logic [63:0] read_data;

    always_ff @(posedge clk) begin
        if (request_transfer && req_write && in_range) begin
            for (int lane = 0; lane < 8; lane++) begin
                if (req_write_mask[lane])
                    storage[index][8 * lane +: 8] <=
                        req_write_data[8 * lane +: 8];
            end
        end
        if (request_transfer && !req_write && in_range)
            read_data <= storage[index];
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rsp_valid <= 1'b0;
            fault     <= 1'b0;
        end else if (request_transfer) begin
            rsp_valid <= !req_write;
            fault     <= !in_range;
        end else begin
            if (rsp_valid && rsp_ready)
                rsp_valid <= 1'b0;
            // A read's fault lives as long as its response; a write's is one
            // cycle, since a write has no response to hold it.
            if (!rsp_valid || rsp_ready)
                fault <= 1'b0;
        end
    end

    // An out-of-range read answers zero, never stale or aliased data.
    assign rsp_read_data = fault ? 64'd0 : read_data;

endmodule

`default_nettype wire
