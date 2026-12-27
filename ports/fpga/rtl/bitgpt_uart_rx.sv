// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// 8N1 UART receiver with majority sampling.  The line passes a two-flop
// synchronizer; a 1->0 edge opens a frame, and each of the ten bits is judged
// by the majority of three samples taken at its centre and SPREAD cycles either
// side of it.  A start bit whose majority is high is a glitch and is dropped.
// A stop bit whose majority is low is a framing error: rx_frame_err pulses and
// the byte is discarded.  The receiver returns to idle right after the stop
// bit's last sample, so a back-to-back frame from a sender up to 2 percent fast
// is caught at its own edge and no timing error accumulates across frames.
// rx_valid pulses for one cycle with rx_data; there is no buffer, so the
// consumer must take the byte within one frame time.  CLKS_PER_BIT >= 8.
module bitgpt_uart_rx #(
    parameter int unsigned CLKS_PER_BIT = 434   // 50 MHz / 115200
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        rx,
    output logic       rx_valid,
    output logic [7:0] rx_data,
    output logic       rx_frame_err
);

    localparam int unsigned CNT_BITS = $clog2(CLKS_PER_BIT);
    localparam int unsigned CENTRE   = CLKS_PER_BIT / 2;
    localparam int unsigned SPREAD   = (CLKS_PER_BIT / 8 > 0) ? CLKS_PER_BIT / 8 : 1;
    localparam int unsigned SYNC_LAT = 3;   // cycles from the line edge to its detection

    // Synchronizer and edge detector.
    logic rx_meta, rx_sync, rx_prev;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rx_meta <= 1'b1;
            rx_sync <= 1'b1;
            rx_prev <= 1'b1;
        end else begin
            rx_meta <= rx;
            rx_sync <= rx_meta;
            rx_prev <= rx_sync;
        end
    end
    wire start_edge = rx_prev && !rx_sync;

    typedef enum logic [1:0] { R_IDLE, R_START, R_DATA, R_STOP } rstate_t;
    rstate_t             state;
    logic [CNT_BITS-1:0] cnt;      // position within the current bit
    logic [2:0]          bit_idx;
    logic [1:0]          votes;    // high samples among the first two of a bit
    logic [7:0]          shift;

    wire first_sample = (cnt == CNT_BITS'(CENTRE - SPREAD));
    wire mid_sample   = (cnt == CNT_BITS'(CENTRE));
    wire last_sample  = (cnt == CNT_BITS'(CENTRE + SPREAD));
    wire bit_end      = (cnt == CNT_BITS'(CLKS_PER_BIT - 1));
    // The third sample is the line itself on the last sample cycle.
    wire majority     = ({1'b0, votes} + {2'b00, rx_sync}) >= 3'd2;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state        <= R_IDLE;
            cnt          <= '0;
            bit_idx      <= 3'd0;
            votes        <= 2'd0;
            shift        <= 8'd0;
            rx_valid     <= 1'b0;
            rx_data      <= 8'd0;
            rx_frame_err <= 1'b0;
        end else begin
            rx_valid     <= 1'b0;
            rx_frame_err <= 1'b0;
            case (state)
                R_IDLE: begin
                    if (start_edge) begin
                        state <= R_START;
                        cnt   <= CNT_BITS'(SYNC_LAT);
                        votes <= 2'd0;
                    end
                end
                R_START: begin
                    cnt <= bit_end ? '0 : cnt + {{(CNT_BITS - 1){1'b0}}, 1'b1};
                    if (first_sample || mid_sample) votes <= votes + {1'b0, rx_sync};
                    if (last_sample && majority) state <= R_IDLE;   // a glitch, not a start bit
                    if (bit_end) begin
                        state   <= R_DATA;
                        bit_idx <= 3'd0;
                        votes   <= 2'd0;
                    end
                end
                R_DATA: begin
                    cnt <= bit_end ? '0 : cnt + {{(CNT_BITS - 1){1'b0}}, 1'b1};
                    if (first_sample || mid_sample) votes <= votes + {1'b0, rx_sync};
                    if (last_sample) shift <= {majority, shift[7:1]};   // LSB first
                    if (bit_end) begin
                        votes   <= 2'd0;
                        bit_idx <= bit_idx + 3'd1;
                        if (bit_idx == 3'd7) state <= R_STOP;
                    end
                end
                R_STOP: begin
                    cnt <= cnt + {{(CNT_BITS - 1){1'b0}}, 1'b1};
                    if (first_sample || mid_sample) votes <= votes + {1'b0, rx_sync};
                    if (last_sample) begin
                        state <= R_IDLE;
                        if (majority) begin
                            rx_valid <= 1'b1;
                            rx_data  <= shift;
                        end else begin
                            rx_frame_err <= 1'b1;
                        end
                    end
                end
                default: state <= R_IDLE;
            endcase
        end
    end

endmodule

`default_nettype wire
