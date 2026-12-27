// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Minimal 8N1 UART transmitter: one byte accepted when tx_valid && tx_ready,
// then ten bit periods of CLKS_PER_BIT cycles each.  tx idles high.
module bitgpt_uart_tx #(
    parameter int unsigned CLKS_PER_BIT = 434  // 50 MHz / 115200
) (
    input  wire       clk,
    input  wire       rst_n,
    input  wire       tx_valid,
    input  wire [7:0] tx_data,
    output wire       tx_ready,
    output wire       tx
);

    localparam int unsigned CNT_BITS = $clog2(CLKS_PER_BIT);

    logic                busy;
    logic [CNT_BITS-1:0] baud_cnt;
    logic [3:0]          bit_idx;
    logic [9:0]          frame;   // {stop, data[7:0], start}, sent LSB first

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            busy     <= 1'b0;
            baud_cnt <= '0;
            bit_idx  <= 4'd0;
            frame    <= 10'h3ff;
        end else if (!busy) begin
            if (tx_valid) begin
                busy     <= 1'b1;
                frame    <= {1'b1, tx_data, 1'b0};
                bit_idx  <= 4'd0;
                baud_cnt <= '0;
            end
        end else if (baud_cnt == CNT_BITS'(CLKS_PER_BIT - 1)) begin
            baud_cnt <= '0;
            frame    <= {1'b1, frame[9:1]};
            if (bit_idx == 4'd9)
                busy <= 1'b0;
            else
                bit_idx <= bit_idx + 4'd1;
        end else begin
            baud_cnt <= baud_cnt + {{(CNT_BITS - 1){1'b0}}, 1'b1};
        end
    end

    assign tx_ready = !busy;
    assign tx       = busy ? frame[0] : 1'b1;

endmodule

`default_nettype wire
