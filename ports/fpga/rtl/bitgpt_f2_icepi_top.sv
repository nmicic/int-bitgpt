// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The F2 fit probe on the Icepi Zero (LFE5U-25F, 50 MHz).
// A thin wrapper: the probe is bitgpt_f2_fit_top compiled with
// BITGPT_F2_MEMORY_EBR defined, which replaces the SPRAM gang by the
// footprint-sized bitgpt_ebr64 and folds its bounds fault into the probe's
// red LED.  Everything else in the probe is the iCE40 netlist's RTL, so the
// ECP5 numbers the F2 gate's ECP5 arm pins measure the same organisation on
// the other part.  The probe's clock port is named for the iCE40 board; here
// it carries the board's 50 MHz, and the Icepi LPF constrains it at 50 MHz.
//
// Reset comes from the configuration init state like the other Icepi tops.
// LEDs are active-high on this board: 0 = probe red (arithmetic error flag or
// memory bounds fault; the LFSR address does leave the footprint, so this one
// flickers by design), 1 = probe green (lane busy), 2 = heartbeat, 3 and 4
// off.  Not a protocol top; nothing on the UART is a frame.
module bitgpt_f2_icepi_top #(
    parameter int unsigned HEARTBEAT_BIT = 25    // led[2] period 1.34 s at 50 MHz
) (
    input  wire       clk,     // 50 MHz, ball M1
    input  wire       usb_rx,  // FT231X transmits to the FPGA, ball K16
    output wire       usb_tx,  // FPGA transmits to the FT231X, ball K15
    output wire [4:0] led
);

    // The initial block is the configuration init value (yosys maps it to the
    // flop init); a plain always block because IEEE 1800 9.2.2.4 forbids a
    // second writer for always_ff variables.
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

    wire led_red_n;
    wire led_green_n;
    bitgpt_f2_fit_top probe (
        .clk_12mhz(clk),
        .reset_n(por[7]),
        .uart_rx(usb_rx),
        .uart_tx(usb_tx),
        .led_red_n(led_red_n),
        .led_green_n(led_green_n)
    );

    assign led = {2'b00, heartbeat[HEARTBEAT_BIT], ~led_green_n, ~led_red_n};

endmodule

`default_nettype wire
