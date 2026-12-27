// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// One packed ternary code and one signed int8 activation per cycle.
// Code 00 skips, 01 adds, 10 subtracts, and 11 is sticky-invalid. The
// arithmetic is exact int32 wrap, matching bitgpt_model.h's accumulator.
module bitgpt_ternary_accumulator (
    input  wire                clk,
    input  wire                rst_n,
    input  wire                in_valid,
    output logic               in_ready,
    input  wire                in_start,
    input  wire                in_last,
    input  wire [1:0]          in_code,
    input  wire signed [7:0]   in_activation,
    output logic               result_valid,
    input  wire                result_ready,
    output logic signed [31:0] result,
    output logic               invalid_code
);

    logic signed [31:0] accumulator;
    logic invalid_accumulator;
    logic signed [31:0] base_accumulator;
    logic signed [31:0] next_accumulator;
    logic next_invalid;

    always_comb begin
        in_ready = !result_valid;
        base_accumulator = in_start ? 32'sd0 : accumulator;
        next_accumulator = base_accumulator;
        case (in_code)
            2'b01:
                next_accumulator = base_accumulator +
                    {{24{in_activation[7]}}, in_activation};
            2'b10:
                next_accumulator = base_accumulator -
                    {{24{in_activation[7]}}, in_activation};
            default:
                next_accumulator = base_accumulator;
        endcase
        next_invalid = (in_start ? 1'b0 : invalid_accumulator) ||
                       (in_code == 2'b11);
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            accumulator <= 32'sd0;
            invalid_accumulator <= 1'b0;
            result_valid <= 1'b0;
            result <= 32'sd0;
            invalid_code <= 1'b0;
        end else begin
            if (result_valid && result_ready)
                result_valid <= 1'b0;
            if (in_valid && in_ready) begin
                accumulator <= next_accumulator;
                invalid_accumulator <= next_invalid;
                if (in_last) begin
                    result <= next_accumulator;
                    invalid_code <= next_invalid;
                    result_valid <= 1'b1;
                end
            end
        end
    end

endmodule

`default_nettype wire
