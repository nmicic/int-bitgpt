// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Narrow scalar wrapper for the F2 structural smoke test. Splitting 128-bit
// values into uint64 halves keeps the C++ driver independent of Verilator's
// internal wide-vector representation.
//
// Besides the arithmetic lane and the ternary accumulator it exposes the two
// memory adapters the F2 probe synthesises, so the compiled smoke drives the
// SPRAM byte mask and the EBR read enable that the fit top ties constant.
//
// With BITGPT_F2_MEMORY_EBR defined (the ECP5 arm) the SPRAM gang is the
// footprint-sized bitgpt_ebr64, exactly as in the fit top.  spram_words tells
// the testbench which footprint it is driving so the same cases run against
// both adapters and the bounds-fault cases run only where a bound exists;
// spram_fault is that adapter's fault, constant zero for the SPRAM gang.
module bitgpt_f2_blocks_sim_top (
    input  wire         clk,
    input  wire         rst_n,
    input  wire         lane_req_valid,
    output wire         lane_req_ready,
    input  wire [2:0]   lane_req_op,
    input  wire [63:0]  lane_req_a_lo,
    input  wire [63:0]  lane_req_a_hi,
    input  wire [63:0]  lane_req_b_lo,
    input  wire [63:0]  lane_req_b_hi,
    output wire         lane_rsp_valid,
    input  wire         lane_rsp_ready,
    output wire [15:0]  lane_rsp_limb,
    output wire [2:0]   lane_rsp_limb_index,
    output wire         lane_rsp_last,
    output wire         lane_divide_by_zero,
    output wire         lane_internal_error,
    input  wire         ternary_valid,
    output wire         ternary_ready,
    input  wire         ternary_start,
    input  wire         ternary_last,
    input  wire [1:0]   ternary_code,
    input  wire [7:0]   ternary_activation,
    output wire         ternary_result_valid,
    input  wire         ternary_result_ready,
    output wire [31:0]  ternary_result,
    output wire         ternary_invalid,
    input  wire         spram_req_valid,
    output wire         spram_req_ready,
    input  wire         spram_req_write,
    input  wire [13:0]  spram_req_address,
    input  wire [63:0]  spram_req_write_data,
    input  wire [7:0]   spram_req_write_mask,
    output wire         spram_rsp_valid,
    input  wire         spram_rsp_ready,
    output wire [63:0]  spram_rsp_read_data,
    output wire         spram_fault,
    output wire [15:0]  spram_words,
    input  wire         ebr_read_enable,
    input  wire [8:0]   ebr_read_address,
    output wire [63:0]  ebr_read_data,
    input  wire         ebr_write_enable,
    input  wire [8:0]   ebr_write_address,
    input  wire [63:0]  ebr_write_data
);

    bitgpt_fixed_math_lane lane (
        .clk(clk),
        .rst_n(rst_n),
        .req_valid(lane_req_valid),
        .req_ready(lane_req_ready),
        .req_op(lane_req_op),
        .req_a({lane_req_a_hi, lane_req_a_lo}),
        .req_b({lane_req_b_hi, lane_req_b_lo}),
        .rsp_valid(lane_rsp_valid),
        .rsp_ready(lane_rsp_ready),
        .rsp_limb(lane_rsp_limb),
        .rsp_limb_index(lane_rsp_limb_index),
        .rsp_last(lane_rsp_last),
        .rsp_divide_by_zero(lane_divide_by_zero),
        .rsp_internal_error(lane_internal_error)
    );

    bitgpt_ternary_accumulator ternary (
        .clk(clk),
        .rst_n(rst_n),
        .in_valid(ternary_valid),
        .in_ready(ternary_ready),
        .in_start(ternary_start),
        .in_last(ternary_last),
        .in_code(ternary_code),
        .in_activation(ternary_activation),
        .result_valid(ternary_result_valid),
        .result_ready(ternary_result_ready),
        .result(ternary_result),
        .invalid_code(ternary_invalid)
    );

`ifdef BITGPT_F2_MEMORY_EBR
    // The footprint-sized EBR adapter the ECP5 probe instantiates.
    localparam integer EBR_WORDS = 5120;
    bitgpt_ebr64 #(.WORDS(EBR_WORDS)) spram (
        .clk(clk),
        .rst_n(rst_n),
        .req_valid(spram_req_valid),
        .req_ready(spram_req_ready),
        .req_write(spram_req_write),
        .req_address(spram_req_address),
        .req_write_data(spram_req_write_data),
        .req_write_mask(spram_req_write_mask),
        .rsp_valid(spram_rsp_valid),
        .rsp_ready(spram_rsp_ready),
        .rsp_read_data(spram_rsp_read_data),
        .fault(spram_fault)
    );
    assign spram_words = 16'(EBR_WORDS);
`else
    // The same four-primitive gang the fit top instantiates, driven through
    // the ports the fit top ties constant.
    bitgpt_spram64 spram (
        .clk(clk),
        .rst_n(rst_n),
        .req_valid(spram_req_valid),
        .req_ready(spram_req_ready),
        .req_write(spram_req_write),
        .req_address(spram_req_address),
        .req_write_data(spram_req_write_data),
        .req_write_mask(spram_req_write_mask),
        .rsp_valid(spram_rsp_valid),
        .rsp_ready(spram_rsp_ready),
        .rsp_read_data(spram_rsp_read_data)
    );
    assign spram_fault = 1'b0;
    assign spram_words = 16'd16384;
`endif

    // The 512 x 64 activation-arena organization from MEMORY.md.
    bitgpt_ebr_bank #(.WIDTH(64), .ADDRESS_BITS(9)) ebr (
        .clk(clk),
        .read_enable(ebr_read_enable),
        .read_address(ebr_read_address),
        .read_data(ebr_read_data),
        .write_enable(ebr_write_enable),
        .write_address(ebr_write_address),
        .write_data(ebr_write_data)
    );

endmodule

`default_nettype wire
