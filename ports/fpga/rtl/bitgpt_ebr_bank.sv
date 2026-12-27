// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Simple-dual-port inferred EBR bank. F2 instantiates the exact organizations
// in MEMORY.md; the block-RAM attribute is an acceptance condition, not a hint
// that the gate is allowed to ignore.
module bitgpt_ebr_bank #(
    parameter integer WIDTH = 64,
    parameter integer ADDRESS_BITS = 9
) (
    input  wire                       clk,
    input  wire                       read_enable,
    input  wire [ADDRESS_BITS-1:0]    read_address,
    output logic [WIDTH-1:0]          read_data,
    input  wire                       write_enable,
    input  wire [ADDRESS_BITS-1:0]    write_address,
    input  wire [WIDTH-1:0]           write_data
);

    localparam integer DEPTH = 1 << ADDRESS_BITS;

    (* ram_style = "block", no_rw_check *)
    logic [WIDTH-1:0] storage [0:DEPTH-1];

    always_ff @(posedge clk) begin
        if (read_enable)
            read_data <= storage[read_address];
        if (write_enable)
            storage[write_address] <= write_data;
    end

endmodule

`default_nettype wire
