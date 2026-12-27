// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Simulation top for bitgpt_uart_rx: the four divisors the port uses, each on
// its own line, so one Verilator build covers 50 MHz and 12 MHz at 115200 and
// at 1 Mbaud.  rx_data packs instance k's byte at bits [8k+7:8k].
module bitgpt_uart_rx_sim_top (
    input  wire        clk,
    input  wire        rst_n,
    input  wire [3:0]  rx,
    output wire [3:0]  rx_valid,
    output wire [31:0] rx_data,
    output wire [3:0]  rx_frame_err
);

    localparam int unsigned DIVISORS [4] = '{434, 104, 50, 12};

    for (genvar k = 0; k < 4; k++) begin : g
        bitgpt_uart_rx #(.CLKS_PER_BIT(DIVISORS[k])) u (
            .clk(clk),
            .rst_n(rst_n),
            .rx(rx[k]),
            .rx_valid(rx_valid[k]),
            .rx_data(rx_data[8*k +: 8]),
            .rx_frame_err(rx_frame_err[k])
        );
    end

endmodule

`default_nettype wire
