// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Simulation top for the F6 transport blocks: the host-to-device chain
// bitgpt_uart_rx -> bitgpt_frame_rx and the device-to-host chain
// bitgpt_frame_tx -> bitgpt_uart_tx, plus one bare bitgpt_crc16 the testbench
// drives directly for the two known answers of PROTOCOL.md:117-119.
//
// rx and tx are the raw serial lines; the testbench bit-bangs 8N1 at
// CLKS_PER_BIT cycles per bit, LSB first, exactly as the board's FT231X does.
// CLKS_PER_BIT is overridable with -GCLKS_PER_BIT and defaults to 434, the
// divisor PROTOCOL.md:28-30 pins for the Icepi Zero at 50 MHz.
//
// No holding register sits between the receiver and the frame layer.  The
// board tops need one (rtl/bitgpt_model_end_icepi_top.sv:78-100) because
// bitgpt_uart_rx has no buffer and its rx_valid is a single cycle; here
// bitgpt_frame_rx accepts a byte unconditionally in that cycle and never
// back-pressures, so there is nothing to hold.
//
// Every port is 64 bits or narrower, the invariant
// sim/bitgpt_engine_sim_top.sv keeps.
module bitgpt_frame_sim_top #(
    parameter int unsigned CLKS_PER_BIT = 434
) (
    input  wire         clk,
    input  wire         rst_n,

    // host -> device
    input  wire         rx,
    output wire         rx_frame_err,
    output wire         frame_valid,
    output wire [7:0]   frame_type,
    output wire [7:0]   frame_seq,
    output wire [15:0]  frame_len,
    output wire         frame_len_ok,
    output wire         frame_crc_ok,
    input  wire         frame_consume,
    input  wire [7:0]   pay_addr,
    output wire [7:0]   pay_data,
    output wire [7:0]   dropped_frames,

    // device -> host
    output wire         tx,
    input  wire         tx_wr_en,
    input  wire [6:0]   tx_wr_addr,
    input  wire [7:0]   tx_wr_data,
    input  wire         tx_send,
    input  wire [7:0]   tx_type,
    input  wire [7:0]   tx_seq,
    input  wire [7:0]   tx_len,
    output wire         tx_busy,

    // the bare CRC-16 for the known answers
    input  wire         kat_clear,
    input  wire         kat_valid,
    input  wire [7:0]   kat_byte,
    output wire [15:0]  kat_crc
);

    wire       rx_valid;
    wire [7:0] rx_data;

    bitgpt_uart_rx #(.CLKS_PER_BIT(CLKS_PER_BIT)) uart_rx (
        .clk(clk),
        .rst_n(rst_n),
        .rx(rx),
        .rx_valid(rx_valid),
        .rx_data(rx_data),
        .rx_frame_err(rx_frame_err)
    );

    bitgpt_frame_rx frame_rx (
        .clk(clk),
        .rst_n(rst_n),
        .in_valid(rx_valid),
        .in_byte(rx_data),
        .frame_valid(frame_valid),
        .frame_type(frame_type),
        .frame_seq(frame_seq),
        .frame_len(frame_len),
        .frame_len_ok(frame_len_ok),
        .frame_crc_ok(frame_crc_ok),
        .frame_consume(frame_consume),
        .pay_addr(pay_addr),
        .pay_data(pay_data),
        .dropped_frames(dropped_frames)
    );

    wire       uart_tx_valid;
    wire [7:0] uart_tx_data;
    wire       uart_tx_ready;

    bitgpt_frame_tx frame_tx (
        .clk(clk),
        .rst_n(rst_n),
        .wr_en(tx_wr_en),
        .wr_addr(tx_wr_addr),
        .wr_data(tx_wr_data),
        .send(tx_send),
        .send_type(tx_type),
        .send_seq(tx_seq),
        .send_len(tx_len),
        .busy(tx_busy),
        .tx_valid(uart_tx_valid),
        .tx_data(uart_tx_data),
        .tx_ready(uart_tx_ready)
    );

    bitgpt_uart_tx #(.CLKS_PER_BIT(CLKS_PER_BIT)) uart_tx (
        .clk(clk),
        .rst_n(rst_n),
        .tx_valid(uart_tx_valid),
        .tx_data(uart_tx_data),
        .tx_ready(uart_tx_ready),
        .tx(tx)
    );

    bitgpt_crc16 kat (
        .clk(clk),
        .rst_n(rst_n),
        .clear(kat_clear),
        .byte_valid(kat_valid),
        .byte_in(kat_byte),
        .crc(kat_crc)
    );

endmodule

`default_nettype wire
