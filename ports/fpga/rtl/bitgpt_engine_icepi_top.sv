// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Engine fit probe on the Icepi Zero (LFE5U-25F, 50 MHz).  The sequencer-
// wrapped inference engine (arenas, lane, LayerNorm, quantizer, matvec,
// attention and embedding units, the TOKEN and RUN sequencer, command and
// debug ports) with the footprint-sized bitgpt_ebr64 behind it, driven by a
// 64-bit LFSR so that no engine input is constant: every cycle the engine is
// idle the exerciser issues either a command (kinds 1..9 plus the unknown kind
// 0, opcodes 0..7 including the two the lane rejects; a RUN's bit count is
// bounded to 1..8 so a random run ends within a few million cycles) or a debug
// access (all eight space codes, all 16,384 footprint addresses, so the bounds
// fault is exercised).  Every result word is folded into a 64-bit signature
// that reaches the LEDs, so nothing the engine computes is optimised away.
//
// This is a fit measurement in the F2 probe's sense: the exerciser stands in
// for the protocol top that F6 adds, its commands are random, the footprint is
// never loaded with the model image and its arenas never hold a real
// activation, so the LEDs prove nothing about parity.  Parity is the engine
// gate's Verilator run over the vector file.  Numbers routed from this top are
// ECP5 cells, never an iCE40 LC, and not a fit claim for the full profile.
//
// Reset comes from the configuration init state like the other Icepi tops,
// through the donor reset synchroniser.  LEDs are active-high: 0 = last
// command faulted (flickers by design: the exerciser sends illegal shapes,
// unknown kinds and out-of-range footprint addresses), 1 = engine busy,
// 2 = heartbeat, 3 = parity of the low signature half, 4 = parity of the high
// half.  Not a protocol top; the UART transmitter idles high.
module bitgpt_engine_icepi_top #(
    parameter int unsigned HEARTBEAT_BIT = 25    // led[2] period 1.34 s at 50 MHz
) (
    input  wire       clk,     // 50 MHz, ball M1
    input  wire       usb_rx,  // FT231X transmits to the FPGA, ball K16 (unused)
    output wire       usb_tx,  // FPGA transmits to the FT231X, ball K15 (idle)
    output wire [4:0] led
);

    logic [7:0] por;
    initial por = 8'd0;
    always @(posedge clk) begin
        if (!por[7])
            por <= por + 8'd1;
    end

    logic [HEARTBEAT_BIT:0] heartbeat;
    initial heartbeat = '0;
    always @(posedge clk) begin
        heartbeat <= heartbeat + 1'b1;
    end

    wire rst_n;
    reset_synchronizer reset_sync (
        .clk(clk),
        .reset_n_async(por[7]),
        .reset_n_sync(rst_n)
    );

    // ------------------------------------------------------------- footprint
    wire        mem_req_valid;
    wire        mem_req_ready;
    wire        mem_req_write;
    wire [13:0] mem_req_address;
    wire [63:0] mem_req_write_data;
    wire [7:0]  mem_req_write_mask;
    wire        mem_rsp_valid;
    wire        mem_rsp_ready;
    wire [63:0] mem_rsp_read_data;
    wire        mem_fault;
    bitgpt_ebr64 #(.WORDS(5120)) footprint (
        .clk(clk),
        .rst_n(rst_n),
        .req_valid(mem_req_valid),
        .req_ready(mem_req_ready),
        .req_write(mem_req_write),
        .req_address(mem_req_address),
        .req_write_data(mem_req_write_data),
        .req_write_mask(mem_req_write_mask),
        .rsp_valid(mem_rsp_valid),
        .rsp_ready(mem_rsp_ready),
        .rsp_read_data(mem_rsp_read_data),
        .fault(mem_fault)
    );

    // ------------------------------------------------------------- exerciser
    // Xorshift64 (Marsaglia's 13/7/17 triple), stepped every cycle.
    logic [63:0] lfsr;
    logic [63:0] x1, x2;
    always_comb begin
        x1 = lfsr ^ (lfsr << 13);
        x2 = x1 ^ (x1 >> 7);
    end
    wire [63:0] lfsr_next = x2 ^ (x2 << 17);

    logic        cmd_valid;
    wire         cmd_ready;
    logic [3:0]  cmd_kind;
    logic [2:0]  cmd_op;
    logic [63:0] cmd_arg0, cmd_arg1, cmd_arg2, cmd_arg3;
    wire         cmd_done;
    wire         cmd_fault;
    wire [3:0]   cmd_fault_code;
    wire         cmd_degenerate;
    wire [63:0]  cmd_result_lo, cmd_result_hi, cmd_aux, cmd_cycles;
    wire         busy;
    // The sequencer's in-flight token counter is a protocol-device signal
    // (PROTOCOL.md:314); this probe top has no use for it.
    wire [31:0]  run_token;
    logic        dbg_valid;
    wire         dbg_ready;
    logic        dbg_write;
    logic [2:0]  dbg_space;
    logic [13:0] dbg_address;
    logic [63:0] dbg_wdata;
    wire         dbg_done;
    wire [63:0]  dbg_rdata;

    // A request is held until accepted (valid/ready), then a fresh one is
    // drawn from the LFSR: lfsr[0] selects command or debug access.
    logic pending;
    logic fault_led;
    logic [63:0] signature;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            lfsr <= 64'h9E37_79B9_7F4A_7C15;
            pending <= 1'b0;
            cmd_valid <= 1'b0;
            dbg_valid <= 1'b0;
            cmd_kind <= 4'd0;
            cmd_op <= 3'd0;
            cmd_arg0 <= 64'd0;
            cmd_arg1 <= 64'd0;
            cmd_arg2 <= 64'd0;
            cmd_arg3 <= 64'd0;
            dbg_write <= 1'b0;
            dbg_space <= 3'd0;
            dbg_address <= 14'd0;
            dbg_wdata <= 64'd0;
            fault_led <= 1'b0;
            signature <= 64'd0;
        end else begin
            lfsr <= lfsr_next;
            if (!pending) begin
                pending <= 1'b1;
                if (lfsr[0]) begin
                    cmd_valid <= 1'b1;
                    cmd_kind <= lfsr[4:1] % 4'd10;          // 0..9: nine kinds and the unknown 0
                    cmd_op <= lfsr[6:4];
                    cmd_arg0 <= {lfsr[31:0], lfsr[63:32]};
                    cmd_arg1 <= lfsr ^ {lfsr[15:0], lfsr[63:16]};
                    cmd_arg2 <= {~lfsr[63:15], 4'd0, lfsr[10:8], ~lfsr[7:0]};  // RUN n in 0..7 (0 faults)
                    cmd_arg3 <= {lfsr[47:0], lfsr[63:48]} ^ signature;
                end else begin
                    dbg_valid <= 1'b1;
                    dbg_write <= lfsr[1];
                    dbg_space <= lfsr[4:2];
                    dbg_address <= lfsr[18:5];
                    dbg_wdata <= lfsr ^ signature;
                end
            end else if (cmd_valid && cmd_ready) begin
                cmd_valid <= 1'b0;
            end else if (dbg_valid && dbg_ready) begin
                dbg_valid <= 1'b0;
            end
            if (cmd_done) begin
                pending <= 1'b0;
                fault_led <= cmd_fault;
                signature <= {signature[62:0], signature[63]} ^ cmd_result_lo ^
                             {cmd_result_hi[31:0], cmd_result_hi[63:32]} ^
                             {cmd_aux[47:0], cmd_aux[63:48]} ^ cmd_cycles ^
                             {58'd0, cmd_fault, cmd_fault_code, cmd_degenerate};
            end
            if (dbg_done) begin
                pending <= 1'b0;
                signature <= {signature[62:0], signature[63]} ^ dbg_rdata;
            end
        end
    end

    bitgpt_sequencer engine (
        .clk(clk),
        .rst_n(rst_n),
        .mem_req_valid(mem_req_valid),
        .mem_req_ready(mem_req_ready),
        .mem_req_write(mem_req_write),
        .mem_req_address(mem_req_address),
        .mem_req_write_data(mem_req_write_data),
        .mem_req_write_mask(mem_req_write_mask),
        .mem_rsp_valid(mem_rsp_valid),
        .mem_rsp_ready(mem_rsp_ready),
        .mem_rsp_read_data(mem_rsp_read_data),
        .mem_fault(mem_fault),
        .cmd_valid(cmd_valid),
        .cmd_ready(cmd_ready),
        .cmd_kind(cmd_kind),
        .cmd_op(cmd_op),
        .cmd_arg0(cmd_arg0),
        .cmd_arg1(cmd_arg1),
        .cmd_arg2(cmd_arg2),
        .cmd_arg3(cmd_arg3),
        .cmd_done(cmd_done),
        .cmd_fault(cmd_fault),
        .cmd_fault_code(cmd_fault_code),
        .cmd_degenerate(cmd_degenerate),
        .cmd_result_lo(cmd_result_lo),
        .cmd_result_hi(cmd_result_hi),
        .cmd_aux(cmd_aux),
        .cmd_cycles(cmd_cycles),
        .busy(busy),
        .run_token(run_token),
        .dbg_valid(dbg_valid),
        .dbg_ready(dbg_ready),
        .dbg_write(dbg_write),
        .dbg_space(dbg_space),
        .dbg_address(dbg_address),
        .dbg_wdata(dbg_wdata),
        .dbg_done(dbg_done),
        .dbg_rdata(dbg_rdata)
    );

    assign usb_tx = 1'b1;
    assign led = {^signature[63:32], ^signature[31:0], heartbeat[HEARTBEAT_BIT],
                  busy, fault_led};

    wire unused_ok = &{1'b0, usb_rx, run_token};

endmodule

`default_nettype wire
