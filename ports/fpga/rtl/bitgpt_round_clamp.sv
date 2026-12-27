// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// round_to_int followed by the BitLinear clamp to [-128, 127], with the
// oracle's exact 64-bit wrapping semantics (bitgpt_model.h, ORACLE_SEMANTICS.md
// "Quantizer"):
//   v >= 0 :  (v + 2^47) >> 48           computed in wrapping int64
//   v <  0 : -((-v + 2^47) >> 48)        the negation and the add both wrap
// The magnitude negation wraps at INT64_MIN and the rounding add wraps inside
// the two 2^47-wide intervals at the extremes; both are reproduced, never
// saturated.  The shifted value fits sixteen bits plus sign, so the int cast
// in the oracle is exact and the final negation needs one more bit.
//
// Two registered stages, so one 64-bit carry chain sits in each cycle: the
// first computes |v| + 2^47 as a single addition (-v + 2^47 == ~v + 2^47 + 1),
// the second negates the 18-bit quotient and clamps.  A value presented with
// in_valid yields its code with out_valid two cycles later.
module bitgpt_round_clamp (
    input  wire               clk,
    input  wire               rst_n,
    input  wire               in_valid,
    input  wire  [63:0]       value,
    output logic              out_valid,
    output logic signed [7:0] code
);
    localparam logic [63:0] HALF = 64'h0000_8000_0000_0000;

    logic               stage1_valid;
    logic               negative;
    logic [63:0]        rounded;
    logic signed [17:0] q;
    logic signed [17:0] r;

    always_comb begin
        q = {{2{rounded[63]}}, rounded[63:48]};
        r = negative ? -q : q;
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            stage1_valid <= 1'b0;
            negative <= 1'b0;
            rounded <= 64'd0;
            out_valid <= 1'b0;
            code <= 8'sd0;
        end else begin
            stage1_valid <= in_valid;
            negative <= value[63];
            rounded <= (value[63] ? ~value : value) + (value[63] ? HALF + 64'd1 : HALF);
            out_valid <= stage1_valid;
            if (r > 18'sd127)
                code <= 8'sd127;
            else if (r < -18'sd128)
                code <= -8'sd128;
            else
                code <= r[7:0];
        end
    end
endmodule

`default_nettype wire
