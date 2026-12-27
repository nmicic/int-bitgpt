// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// SLIP framing on the way out, RFC 1055 as PROTOCOL.md:96-103 fixes it.  The
// producer hands over the unescaped frame one byte at a time through a
// ready/valid handshake and marks the last byte with in_last; this module
// expands 0xC0 to ESC ESC_END and 0xDB to ESC ESC_ESC as the bytes go past and
// appends the trailing END.  Nothing is buffered but the byte in flight, so
// the TX staging memory holds the unescaped frame only and never its expanded
// copy, which is what keeps that buffer at the 128 bytes MEMORY.md prices.
//
//   in_valid/in_ready  a byte is taken on the edge where both are high.
//                      in_ready is high only between bytes, so the producer
//                      sees at most one byte accepted per handshake.
//   in_last            asserted with the final byte of the frame: the END is
//                      emitted after that byte's escape expansion.
//   tx_valid/tx_data   to bitgpt_uart_tx; a byte leaves when tx_ready is high.
//   frame_done         one cycle when tx_ready returns high after the END,
//                      i.e. when the trailing END has finished shifting out of
//                      the UART, not merely when the UART accepted it.
//
// A leading END is not emitted.  PROTOCOL.md:106 permits one but does not
// require it, and the device answers only frames the host already delimited.
module bitgpt_slip_tx (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        in_valid,
    input  wire [7:0]  in_byte,
    input  wire        in_last,
    output wire        in_ready,
    output logic       tx_valid,
    output logic [7:0] tx_data,
    input  wire        tx_ready,
    output logic       frame_done
);

    localparam logic [7:0] SLIP_END     = 8'hc0;
    localparam logic [7:0] SLIP_ESC     = 8'hdb;
    localparam logic [7:0] SLIP_ESC_END = 8'hdc;
    localparam logic [7:0] SLIP_ESC_ESC = 8'hdd;

    typedef enum logic [2:0] {
        T_IDLE, T_DATA, T_ESC, T_CODE, T_END, T_DRAIN
    } tstate_t;
    tstate_t    state;
    logic [7:0] hold;     // the literal byte in T_DATA, the escape code in T_CODE
    logic       last_q;

    assign in_ready = (state == T_IDLE);

    always_comb begin
        tx_valid = 1'b0;
        tx_data  = 8'd0;
        case (state)
            T_DATA: begin tx_valid = 1'b1; tx_data = hold;     end
            T_ESC:  begin tx_valid = 1'b1; tx_data = SLIP_ESC; end
            T_CODE: begin tx_valid = 1'b1; tx_data = hold;     end
            T_END:  begin tx_valid = 1'b1; tx_data = SLIP_END; end
            default: begin tx_valid = 1'b0; tx_data = 8'd0;    end
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state      <= T_IDLE;
            hold       <= 8'd0;
            last_q     <= 1'b0;
            frame_done <= 1'b0;
        end else begin
            frame_done <= 1'b0;
            case (state)
                T_IDLE: begin
                    if (in_valid) begin
                        last_q <= in_last;
                        if (in_byte == SLIP_END) begin
                            hold  <= SLIP_ESC_END;
                            state <= T_ESC;
                        end else if (in_byte == SLIP_ESC) begin
                            hold  <= SLIP_ESC_ESC;
                            state <= T_ESC;
                        end else begin
                            hold  <= in_byte;
                            state <= T_DATA;
                        end
                    end
                end
                T_DATA: if (tx_ready) state <= last_q ? T_END : T_IDLE;
                T_ESC:  if (tx_ready) state <= T_CODE;
                T_CODE: if (tx_ready) state <= last_q ? T_END : T_IDLE;
                T_END:  if (tx_ready) state <= T_DRAIN;
                T_DRAIN: begin
                    if (tx_ready) begin
                        frame_done <= 1'b1;
                        state      <= T_IDLE;
                    end
                end
                default: state <= T_IDLE;
            endcase
        end
    end

endmodule

`default_nettype wire
