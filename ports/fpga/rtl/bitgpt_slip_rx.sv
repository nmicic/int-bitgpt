// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// SLIP de-framing, RFC 1055 as PROTOCOL.md:96-107 fixes it: END 0xC0,
// ESC 0xDB, ESC_END 0xDC, ESC_ESC 0xDD.  One byte in per in_valid pulse, one
// unescaped byte out per out_valid pulse; there is no backpressure in either
// direction, so the consumer must take out_byte in the cycle out_valid is
// high.  in_valid may be asserted on consecutive cycles.
//
//   frame_end    one cycle on an END that closes a frame carrying at least
//                one byte.  A leading END and two consecutive ENDs produce
//                nothing at all: PROTOCOL.md:105-107 permits the leading END
//                as a line flush and ignores the empty frame.
//   frame_abort  one cycle on the escape violation of PROTOCOL.md:1187, an
//                ESC followed by any byte other than ESC_END or ESC_ESC.  The
//                frame is discarded and no frame_end is produced for it.
//
// Two sub-cases of the violation, both discarding, differ only in where the
// receiver resynchronizes.  ESC followed by an ordinary byte leaves the
// remainder of the frame unread: the module waits for the next END, which is
// consumed as the boundary and produces no frame_end, mirroring the
// discard-until-the-next-END wording of PROTOCOL.md:1188-1189.  ESC followed
// by END is a violation whose own END is already the boundary, so the frame is
// discarded and the very next byte opens a new frame.
module bitgpt_slip_rx (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        in_valid,
    input  wire [7:0]  in_byte,
    output logic       out_valid,
    output logic [7:0] out_byte,
    output logic       frame_end,
    output logic       frame_abort
);

    localparam logic [7:0] SLIP_END     = 8'hc0;
    localparam logic [7:0] SLIP_ESC     = 8'hdb;
    localparam logic [7:0] SLIP_ESC_END = 8'hdc;
    localparam logic [7:0] SLIP_ESC_ESC = 8'hdd;

    typedef enum logic [1:0] { S_DATA, S_ESC, S_DISCARD } sstate_t;
    sstate_t state;
    logic    have;   // at least one byte seen since the last frame boundary

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state       <= S_DATA;
            have        <= 1'b0;
            out_valid   <= 1'b0;
            out_byte    <= 8'd0;
            frame_end   <= 1'b0;
            frame_abort <= 1'b0;
        end else begin
            out_valid   <= 1'b0;
            frame_end   <= 1'b0;
            frame_abort <= 1'b0;
            if (in_valid) begin
                case (state)
                    S_DATA: begin
                        if (in_byte == SLIP_END) begin
                            frame_end <= have;      // an empty frame is silent
                            have      <= 1'b0;
                        end else if (in_byte == SLIP_ESC) begin
                            state <= S_ESC;
                            have  <= 1'b1;
                        end else begin
                            out_valid <= 1'b1;
                            out_byte  <= in_byte;
                            have      <= 1'b1;
                        end
                    end
                    S_ESC: begin
                        state <= S_DATA;
                        if (in_byte == SLIP_ESC_END) begin
                            out_valid <= 1'b1;
                            out_byte  <= SLIP_END;
                        end else if (in_byte == SLIP_ESC_ESC) begin
                            out_valid <= 1'b1;
                            out_byte  <= SLIP_ESC;
                        end else if (in_byte == SLIP_END) begin
                            frame_abort <= 1'b1;    // the END is the boundary
                            have        <= 1'b0;
                        end else begin
                            frame_abort <= 1'b1;
                            state       <= S_DISCARD;
                        end
                    end
                    S_DISCARD: begin
                        if (in_byte == SLIP_END) begin
                            state <= S_DATA;
                            have  <= 1'b0;
                        end
                    end
                    default: state <= S_DATA;
                endcase
            end
        end
    end

endmodule

`default_nettype wire
