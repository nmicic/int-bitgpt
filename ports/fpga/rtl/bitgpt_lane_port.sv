// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Scheduler-facing wrapper around the F2 arithmetic lane.  The lane answers
// every request with eight 16-bit limbs in any order; this block collects
// them into one 128-bit result, ORs the divide-by-zero and internal-error
// flags over the response, and raises a one-cycle done pulse on the last
// limb.  Exactly one request is in flight at a time, which is all the
// sequential engine ever issues.
module bitgpt_lane_port (
    input  wire          clk,
    input  wire          rst_n,
    input  wire          req_valid,
    output logic         req_ready,
    input  wire [2:0]    req_op,
    input  wire [127:0]  req_a,
    input  wire [127:0]  req_b,
    output logic         busy,
    output logic         done,
    output logic [127:0] result,
    output logic         divide_by_zero,
    output logic         internal_error
);
    logic        lane_req_ready;
    logic        rsp_valid;
    logic [15:0] rsp_limb;
    logic [2:0]  rsp_limb_index;
    logic        rsp_last;
    logic        rsp_divide_by_zero;
    logic        rsp_internal_error;

    bitgpt_fixed_math_lane lane (
        .clk(clk),
        .rst_n(rst_n),
        .req_valid(req_valid && !busy),
        .req_ready(lane_req_ready),
        .req_op(req_op),
        .req_a(req_a),
        .req_b(req_b),
        .rsp_valid(rsp_valid),
        .rsp_ready(1'b1),
        .rsp_limb(rsp_limb),
        .rsp_limb_index(rsp_limb_index),
        .rsp_last(rsp_last),
        .rsp_divide_by_zero(rsp_divide_by_zero),
        .rsp_internal_error(rsp_internal_error)
    );

    assign req_ready = lane_req_ready && !busy;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            busy <= 1'b0;
            done <= 1'b0;
            result <= 128'd0;
            divide_by_zero <= 1'b0;
            internal_error <= 1'b0;
        end else begin
            done <= 1'b0;
            if (req_valid && req_ready) begin
                busy <= 1'b1;
                result <= 128'd0;
                divide_by_zero <= 1'b0;
                internal_error <= 1'b0;
            end
            if (busy && rsp_valid) begin
                case (rsp_limb_index)
                    3'd0: result[15:0]    <= rsp_limb;
                    3'd1: result[31:16]   <= rsp_limb;
                    3'd2: result[47:32]   <= rsp_limb;
                    3'd3: result[63:48]   <= rsp_limb;
                    3'd4: result[79:64]   <= rsp_limb;
                    3'd5: result[95:80]   <= rsp_limb;
                    3'd6: result[111:96]  <= rsp_limb;
                    default: result[127:112] <= rsp_limb;
                endcase
                divide_by_zero <= divide_by_zero | rsp_divide_by_zero;
                internal_error <= internal_error | rsp_internal_error;
                if (rsp_last) begin
                    busy <= 1'b0;
                    done <= 1'b1;
                end
            end
        end
    end
endmodule

`default_nettype wire
