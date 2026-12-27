// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Four UltraPlus SPRAMs ganged into the MEMORY.md contract: 16,384 x 64,
// one shared address and one outstanding request. The primitive powers up
// unknown; no initialization assumption is made.
module bitgpt_spram64 (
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
    output wire [63:0]  rsp_read_data
);

    wire request_transfer = req_valid && req_ready;
    wire [15:0] primitive_dataout [0:3];

    // The primitive registers DATAOUT, so a read response lands the cycle
    // after its request. Accepting a new request whenever the outstanding
    // response is being consumed sustains the one 64-bit word per cycle that
    // MEMORY.md specifies; gating on !rsp_valid alone would halve it.
    always_comb begin
        req_ready = !rsp_valid || rsp_ready;
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rsp_valid <= 1'b0;
        end else if (request_transfer) begin
            // Writes return no data. Raising rsp_valid for them would publish
            // whatever DATAOUT holds, which is not the written word.
            rsp_valid <= !req_write;
        end else if (rsp_valid && rsp_ready) begin
            rsp_valid <= 1'b0;
        end
    end

    genvar bank;
    generate
        for (bank = 0; bank < 4; bank = bank + 1) begin : g_spram
            SB_SPRAM256KA storage (
                .ADDRESS(req_address),
                .DATAIN(req_write_data[16 * bank +: 16]),
                .MASKWREN({
                    {2{req_write_mask[2 * bank + 1]}},
                    {2{req_write_mask[2 * bank]}}
                }),
                .WREN(request_transfer && req_write),
                .CHIPSELECT(request_transfer),
                .CLOCK(clk),
                .STANDBY(1'b0),
                .SLEEP(1'b0),
                .POWEROFF(1'b1),
                .DATAOUT(primitive_dataout[bank])
            );
        end
    endgenerate

    assign rsp_read_data = {
        primitive_dataout[3],
        primitive_dataout[2],
        primitive_dataout[1],
        primitive_dataout[0]
    };

endmodule

`default_nettype wire
