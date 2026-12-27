// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Engine simulation top: the sequencer-wrapped engine with its footprint memory,
// every port at most 64 bits wide so the C++ driver stays independent of the
// simulator's wide-vector representation.  The footprint is the ECP5 EBR
// adapter at the model's 5,120-word footprint, as in the F2 ECP5 arm.
module bitgpt_engine_sim_top (
    input  wire         clk,
    input  wire         rst_n,
    input  wire         cmd_valid,
    output wire         cmd_ready,
    input  wire [3:0]   cmd_kind,
    input  wire [2:0]   cmd_op,
    input  wire [63:0]  cmd_arg0,
    input  wire [63:0]  cmd_arg1,
    input  wire [63:0]  cmd_arg2,
    input  wire [63:0]  cmd_arg3,
    output wire         cmd_done,
    output wire         cmd_fault,
    output wire [3:0]   cmd_fault_code,
    output wire         cmd_degenerate,
    output wire [63:0]  cmd_result_lo,
    output wire [63:0]  cmd_result_hi,
    output wire [63:0]  cmd_aux,
    output wire [63:0]  cmd_cycles,
    output wire         busy,
    input  wire         dbg_valid,
    output wire         dbg_ready,
    input  wire         dbg_write,
    input  wire [2:0]   dbg_space,
    input  wire [13:0]  dbg_address,
    input  wire [63:0]  dbg_wdata,
    output wire         dbg_done,
    output wire [63:0]  dbg_rdata,
    output wire         mem_fault
);
    logic        mem_req_valid, mem_req_ready, mem_req_write, mem_rsp_valid, mem_rsp_ready;
    logic [13:0] mem_req_address;
    logic [63:0] mem_req_write_data, mem_rsp_read_data;
    logic [7:0]  mem_req_write_mask;

    bitgpt_ebr64 #(.WORDS(5120)) footprint (
        .clk(clk), .rst_n(rst_n),
        .req_valid(mem_req_valid), .req_ready(mem_req_ready), .req_write(mem_req_write),
        .req_address(mem_req_address), .req_write_data(mem_req_write_data),
        .req_write_mask(mem_req_write_mask),
        .rsp_valid(mem_rsp_valid), .rsp_ready(mem_rsp_ready), .rsp_read_data(mem_rsp_read_data),
        .fault(mem_fault));

    // The sequencer's in-flight token counter is a protocol-device signal
    // (PROTOCOL.md:314); this top has no use for it.
    wire [31:0] run_token;
    wire unused_run_token = &{1'b0, run_token};

    bitgpt_sequencer engine (
        .clk(clk), .rst_n(rst_n),
        .mem_req_valid(mem_req_valid), .mem_req_ready(mem_req_ready), .mem_req_write(mem_req_write),
        .mem_req_address(mem_req_address), .mem_req_write_data(mem_req_write_data),
        .mem_req_write_mask(mem_req_write_mask), .mem_rsp_valid(mem_rsp_valid),
        .mem_rsp_ready(mem_rsp_ready), .mem_rsp_read_data(mem_rsp_read_data), .mem_fault(mem_fault),
        .cmd_valid(cmd_valid), .cmd_ready(cmd_ready), .cmd_kind(cmd_kind), .cmd_op(cmd_op),
        .cmd_arg0(cmd_arg0), .cmd_arg1(cmd_arg1), .cmd_arg2(cmd_arg2), .cmd_arg3(cmd_arg3),
        .cmd_done(cmd_done), .cmd_fault(cmd_fault), .cmd_fault_code(cmd_fault_code),
        .cmd_degenerate(cmd_degenerate), .cmd_result_lo(cmd_result_lo), .cmd_result_hi(cmd_result_hi),
        .cmd_aux(cmd_aux), .cmd_cycles(cmd_cycles), .busy(busy),
        .run_token(run_token),
        .dbg_valid(dbg_valid), .dbg_ready(dbg_ready), .dbg_write(dbg_write), .dbg_space(dbg_space),
        .dbg_address(dbg_address), .dbg_wdata(dbg_wdata), .dbg_done(dbg_done), .dbg_rdata(dbg_rdata));
endmodule

`default_nettype wire
