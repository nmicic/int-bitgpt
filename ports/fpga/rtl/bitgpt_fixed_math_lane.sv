// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// One time-multiplexed BitGPT fixed-math lane. Requests are held stable until
// req_ready; results are eight little-endian 16-bit limbs. This is the natural
// interface to the memory-backed scheduler and avoids fabric-wide operand and
// result registers.
//
// The compact nonlinear controller and direct full-width products share one
// SB_MAC16. One limb-serial divider serves Q16.48 fp_div and 128-bit
// fp_w_divs. F2 establishes structure/fit/latency; parity remains F3's gate.
//
// Opcodes 6 and 7 are undefined. The lane consumes them and answers with eight
// zero limbs flagged rsp_internal_error, so a scheduler that issues one gets a
// response instead of a lane that never raises req_ready again. The same flag
// carries the divider's invariant error. For fp_div the low four limbs are the
// oracle's int64 result; limbs 4-7 hold the exact quotient's upper half, which
// the oracle's fp_w_to_i64 narrowing discards.
module bitgpt_fixed_math_lane (
    input  wire          clk,
    input  wire          rst_n,
    input  wire          req_valid,
    output logic         req_ready,
    input  wire [2:0]    req_op,
    input  wire [127:0]  req_a,
    input  wire [127:0]  req_b,
    output logic         rsp_valid,
    input  wire          rsp_ready,
    output logic [15:0]  rsp_limb,
    output logic [2:0]   rsp_limb_index,
    output logic         rsp_last,
    output logic         rsp_divide_by_zero,
    output logic         rsp_internal_error
);

    localparam logic [2:0] OP_FP_MUL   = 3'd0;
    localparam logic [2:0] OP_WIDE_MUL = 3'd1;
    localparam logic [2:0] OP_FP_DIV   = 3'd2;
    localparam logic [2:0] OP_WIDE_DIV = 3'd3;
    localparam logic [2:0] OP_SAFE_EXP = 3'd4;
    localparam logic [2:0] OP_INV_SQRT = 3'd5;

    localparam logic [2:0] CONTROLLER_FP_MUL   = 3'd1;
    localparam logic [2:0] CONTROLLER_SAFE_EXP = 3'd3;
    localparam logic [2:0] CONTROLLER_INV_SQRT = 3'd4;
    localparam logic [1:0] MULTIPLY_FULL = 2'd3;

    typedef enum logic [2:0] {
        ST_IDLE,
        ST_CONTROLLER_REQ,
        ST_CONTROLLER_WAIT,
        ST_MULTIPLY_REQ,
        ST_MULTIPLY_WAIT,
        ST_DIVIDE_REQ,
        ST_DIVIDE_WAIT,
        ST_REJECT
    } state_t;

    state_t state;
    logic [2:0] controller_op;
    logic [2:0] response_index;
    logic divide_result_is_wide;
    wire illegal_op = req_op[2] && req_op[1];

    logic controller_req_valid;
    wire controller_req_ready;
    wire controller_rsp_valid;
    logic controller_rsp_ready;
    wire [63:0] controller_rsp_result;
    wire controller_mul_req_valid;
    logic controller_mul_req_ready;
    wire [63:0] controller_mul_req_a;
    wire [63:0] controller_mul_req_b;
    wire controller_mul_req_b_is_16;
    wire [1:0] controller_mul_req_shift;
    logic controller_mul_rsp_valid;
    wire controller_mul_rsp_ready;
    logic [15:0] controller_mul_rsp_limb;
    logic [1:0] controller_mul_rsp_limb_index;
    logic controller_mul_rsp_last;

    logic shared_mul_req_valid;
    wire shared_mul_req_ready;
    logic [63:0] shared_mul_req_a;
    logic [63:0] shared_mul_req_b;
    logic shared_mul_req_b_is_16;
    logic [1:0] shared_mul_req_shift;
    wire shared_mul_rsp_valid;
    logic shared_mul_rsp_ready;
    wire [15:0] shared_mul_rsp_limb;
    wire [2:0] shared_mul_rsp_limb_index;
    wire shared_mul_rsp_last;

    logic divider_req_valid;
    wire divider_req_ready;
    wire divider_rsp_valid;
    logic divider_rsp_ready;
    wire [15:0] divider_rsp_limb;
    wire [2:0] divider_rsp_limb_index;
    wire divider_rsp_last;
    wire divider_rsp_divide_by_zero;
    wire divider_rsp_invariant_error;

    logic [15:0] controller_selected_limb;
    always_comb begin
        case (response_index)
            3'd0: controller_selected_limb =
                controller_rsp_result[15:0];
            3'd1: controller_selected_limb =
                controller_rsp_result[31:16];
            3'd2: controller_selected_limb =
                controller_rsp_result[47:32];
            3'd3: controller_selected_limb =
                controller_rsp_result[63:48];
            default: controller_selected_limb =
                {16{controller_rsp_result[63]}};
        endcase
    end

    always_comb begin
        req_ready = 1'b0;
        rsp_valid = 1'b0;
        rsp_limb = 16'd0;
        rsp_limb_index = 3'd0;
        rsp_last = 1'b0;
        rsp_divide_by_zero = 1'b0;
        rsp_internal_error = 1'b0;

        controller_req_valid = 1'b0;
        controller_rsp_ready = 1'b0;
        divider_req_valid = 1'b0;
        divider_rsp_ready = 1'b0;

        shared_mul_req_valid = 1'b0;
        shared_mul_req_a = req_a[63:0];
        shared_mul_req_b = req_b[63:0];
        shared_mul_req_b_is_16 = 1'b0;
        shared_mul_req_shift = MULTIPLY_FULL;
        shared_mul_rsp_ready = 1'b0;
        controller_mul_req_ready = 1'b0;
        controller_mul_rsp_valid = 1'b0;
        controller_mul_rsp_limb = shared_mul_rsp_limb;
        controller_mul_rsp_limb_index = shared_mul_rsp_limb_index[1:0];
        controller_mul_rsp_last = shared_mul_rsp_last;

        if ((state == ST_CONTROLLER_REQ) ||
            (state == ST_CONTROLLER_WAIT)) begin
            shared_mul_req_valid = controller_mul_req_valid;
            shared_mul_req_a = controller_mul_req_a;
            shared_mul_req_b = controller_mul_req_b;
            shared_mul_req_b_is_16 = controller_mul_req_b_is_16;
            shared_mul_req_shift = controller_mul_req_shift;
            shared_mul_rsp_ready = controller_mul_rsp_ready;
            controller_mul_req_ready = shared_mul_req_ready;
            controller_mul_rsp_valid = shared_mul_rsp_valid;
        end

        case (state)
            ST_IDLE: begin
                // Undefined opcodes are consumed here and rejected below.
                req_ready = req_valid && illegal_op;
            end
            ST_CONTROLLER_REQ: begin
                controller_req_valid = req_valid;
                req_ready = controller_req_ready;
            end
            ST_CONTROLLER_WAIT: begin
                rsp_valid = controller_rsp_valid;
                rsp_limb = controller_selected_limb;
                rsp_limb_index = response_index;
                rsp_last = response_index == 3'd7;
                controller_rsp_ready = rsp_valid && rsp_ready && rsp_last;
            end
            ST_MULTIPLY_REQ: begin
                shared_mul_req_valid = req_valid;
                req_ready = shared_mul_req_ready;
            end
            ST_MULTIPLY_WAIT: begin
                rsp_valid = shared_mul_rsp_valid;
                rsp_limb = shared_mul_rsp_limb;
                rsp_limb_index = shared_mul_rsp_limb_index;
                rsp_last = shared_mul_rsp_last;
                shared_mul_rsp_ready = rsp_ready;
            end
            ST_DIVIDE_REQ: begin
                divider_req_valid = req_valid;
                req_ready = divider_req_ready;
            end
            ST_DIVIDE_WAIT: begin
                rsp_valid = divider_rsp_valid;
                rsp_limb = divider_rsp_limb;
                rsp_limb_index = divider_rsp_limb_index;
                rsp_last = divider_rsp_last;
                rsp_divide_by_zero = divider_rsp_divide_by_zero;
                rsp_internal_error = divider_rsp_invariant_error;
                divider_rsp_ready = rsp_ready;
            end
            ST_REJECT: begin
                rsp_valid = 1'b1;
                rsp_limb = 16'd0;
                rsp_limb_index = response_index;
                rsp_last = response_index == 3'd7;
                rsp_internal_error = 1'b1;
            end
            default: begin end
        endcase
    end

    bitgpt_nonlinear_controller nonlinear (
        .clk(clk),
        .rst_n(rst_n),
        .req_valid(controller_req_valid),
        .req_ready(controller_req_ready),
        .req_op(controller_op),
        .req_a(req_a[63:0]),
        .req_b(req_b[63:0]),
        .rsp_valid(controller_rsp_valid),
        .rsp_ready(controller_rsp_ready),
        .rsp_result(controller_rsp_result),
        .mul_req_valid(controller_mul_req_valid),
        .mul_req_ready(controller_mul_req_ready),
        .mul_req_a(controller_mul_req_a),
        .mul_req_b(controller_mul_req_b),
        .mul_req_b_is_16(controller_mul_req_b_is_16),
        .mul_req_shift(controller_mul_req_shift),
        .mul_rsp_valid(controller_mul_rsp_valid),
        .mul_rsp_ready(controller_mul_rsp_ready),
        .mul_rsp_limb(controller_mul_rsp_limb),
        .mul_rsp_limb_index(controller_mul_rsp_limb_index),
        .mul_rsp_last(controller_mul_rsp_last)
    );

    bitgpt_wide_mul_serial shared_multiplier (
        .clk(clk),
        .rst_n(rst_n),
        .req_valid(shared_mul_req_valid),
        .req_ready(shared_mul_req_ready),
        .req_a(shared_mul_req_a),
        .req_b(shared_mul_req_b),
        .req_b_is_16(shared_mul_req_b_is_16),
        .req_shift(shared_mul_req_shift),
        .rsp_valid(shared_mul_rsp_valid),
        .rsp_ready(shared_mul_rsp_ready),
        .rsp_limb(shared_mul_rsp_limb),
        .rsp_limb_index(shared_mul_rsp_limb_index),
        .rsp_last(shared_mul_rsp_last)
    );

    bitgpt_signed_divider shared_divider (
        .clk(clk),
        .rst_n(rst_n),
        .req_valid(divider_req_valid),
        .req_ready(divider_req_ready),
        .req_numerator(req_a),
        .req_denominator(req_b),
        .req_fraction_bits(divide_result_is_wide ? 6'd0 : 6'd48),
        .rsp_valid(divider_rsp_valid),
        .rsp_ready(divider_rsp_ready),
        .rsp_limb(divider_rsp_limb),
        .rsp_limb_index(divider_rsp_limb_index),
        .rsp_last(divider_rsp_last),
        .rsp_divide_by_zero(divider_rsp_divide_by_zero),
        .rsp_invariant_error(divider_rsp_invariant_error)
    );

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= ST_IDLE;
            controller_op <= CONTROLLER_FP_MUL;
            response_index <= 3'd0;
            divide_result_is_wide <= 1'b0;
        end else begin
            case (state)
                ST_IDLE: begin
                    if (req_valid) begin
                        case (req_op)
                            OP_FP_MUL: begin
                                controller_op <= CONTROLLER_FP_MUL;
                                state <= ST_CONTROLLER_REQ;
                            end
                            OP_WIDE_MUL:
                                state <= ST_MULTIPLY_REQ;
                            OP_FP_DIV: begin
                                divide_result_is_wide <= 1'b0;
                                state <= ST_DIVIDE_REQ;
                            end
                            OP_WIDE_DIV: begin
                                divide_result_is_wide <= 1'b1;
                                state <= ST_DIVIDE_REQ;
                            end
                            OP_SAFE_EXP: begin
                                controller_op <= CONTROLLER_SAFE_EXP;
                                state <= ST_CONTROLLER_REQ;
                            end
                            OP_INV_SQRT: begin
                                controller_op <= CONTROLLER_INV_SQRT;
                                state <= ST_CONTROLLER_REQ;
                            end
                            default: begin
                                response_index <= 3'd0;
                                state <= ST_REJECT;
                            end
                        endcase
                    end
                end

                ST_CONTROLLER_REQ: begin
                    if (controller_req_valid && controller_req_ready) begin
                        response_index <= 3'd0;
                        state <= ST_CONTROLLER_WAIT;
                    end
                end

                ST_CONTROLLER_WAIT: begin
                    if (rsp_valid && rsp_ready) begin
                        if (rsp_last) begin
                            response_index <= 3'd0;
                            state <= ST_IDLE;
                        end else begin
                            response_index <= response_index + 3'd1;
                        end
                    end
                end

                ST_MULTIPLY_REQ: begin
                    if (shared_mul_req_valid && shared_mul_req_ready)
                        state <= ST_MULTIPLY_WAIT;
                end

                ST_MULTIPLY_WAIT: begin
                    if (rsp_valid && rsp_ready && rsp_last)
                        state <= ST_IDLE;
                end

                ST_DIVIDE_REQ: begin
                    if (divider_req_valid && divider_req_ready)
                        state <= ST_DIVIDE_WAIT;
                end

                ST_DIVIDE_WAIT: begin
                    if (rsp_valid && rsp_ready && rsp_last)
                        state <= ST_IDLE;
                end

                ST_REJECT: begin
                    if (rsp_valid && rsp_ready) begin
                        if (rsp_last) begin
                            response_index <= 3'd0;
                            state <= ST_IDLE;
                        end else begin
                            response_index <= response_index + 3'd1;
                        end
                    end
                end

                default: state <= ST_IDLE;
            endcase
        end
    end

endmodule

`default_nettype wire
