// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Limb-serial restoring signed divider shared by fp_div and fp_w_divs.
// Numerator, denominator, remainder, and tentative difference occupy one EBR;
// every add/subtract is 16 bits wide. The result is the low 128 bits of
// trunc((numerator << fraction_bits) / denominator), with sign restored only
// after unsigned magnitude division.
module bitgpt_signed_divider (
    input  wire          clk,
    input  wire          rst_n,
    input  wire          req_valid,
    output logic         req_ready,
    input  wire [127:0]  req_numerator,
    input  wire [127:0]  req_denominator,
    input  wire [5:0]    req_fraction_bits,
    output logic         rsp_valid,
    input  wire          rsp_ready,
    output logic [15:0]  rsp_limb,
    output logic [2:0]   rsp_limb_index,
    output logic         rsp_last,
    output logic         rsp_divide_by_zero,
    output logic         rsp_invariant_error
);

    localparam logic [7:0] NUM_BASE  = 8'd0;
    localparam logic [7:0] DEN_BASE  = 8'd8;
    localparam logic [7:0] REM_BASE  = 8'd16;
    localparam logic [7:0] DIFF_BASE = 8'd24;
    localparam logic [7:0] QUOT_BASE = 8'd32;

    typedef enum logic [4:0] {
        ST_IDLE,
        ST_LOAD_NUM,
        ST_LOAD_DEN,
        ST_CLEAR,
        ST_NUM_REQ,
        ST_NUM_CAPTURE,
        ST_SHIFT_REQ,
        ST_SHIFT_WRITE,
        ST_SUB_REM_REQ,
        ST_SUB_DEN_REQ,
        ST_SUB_WRITE,
        ST_COPY_REQ,
        ST_COPY_WRITE,
        ST_FINISH_BIT,
        ST_EMIT_REQ,
        ST_EMIT_CAPTURE,
        ST_EMIT
    } state_t;

    state_t state;
    logic [2:0] limb_index;
    logic [7:0] bit_index;
    logic [5:0] fraction_bits;
    logic numerator_negative;
    logic denominator_negative;
    logic result_negative;
    logic conversion_carry;
    logic denominator_nonzero;
    logic shift_carry;
    logic subtract_borrow;
    logic [15:0] remainder_limb;
    logic quotient_bit;
    logic [14:0] quotient_partial;
    logic sign_carry;
    logic zero_result;
    logic [15:0] response_limb;
    logic [2:0] response_limb_index;

    logic memory_read_enable;
    logic [7:0] memory_read_address;
    logic [15:0] memory_read_data;
    logic memory_write_enable;
    logic [7:0] memory_write_address;
    logic [15:0] memory_write_data;

    logic [15:0] request_numerator_limb;
    logic [15:0] request_denominator_limb;
    logic [15:0] selected_request_limb;
    logic selected_request_negative;
    logic [16:0] conversion_sum;
    logic [15:0] converted_request_limb;
    logic [7:0] numerator_bit_offset;
    logic [16:0] subtract_sum;
    logic [16:0] sign_sum;
    wire [15:0] quotient_with_bit = {quotient_partial, quotient_bit};

    function automatic logic [15:0] select_request_limb(
        input logic [127:0] value,
        input logic [2:0] index
    );
        begin
            case (index)
                3'd0: select_request_limb = value[15:0];
                3'd1: select_request_limb = value[31:16];
                3'd2: select_request_limb = value[47:32];
                3'd3: select_request_limb = value[63:48];
                3'd4: select_request_limb = value[79:64];
                3'd5: select_request_limb = value[95:80];
                3'd6: select_request_limb = value[111:96];
                default: select_request_limb = value[127:112];
            endcase
        end
    endfunction

    limb_scratch_ram work_ram (
        .clk(clk),
        .read_enable(memory_read_enable),
        .read_address(memory_read_address),
        .read_data(memory_read_data),
        .write_enable(memory_write_enable),
        .write_address(memory_write_address),
        .write_data(memory_write_data)
    );

    always_comb begin
        req_ready = (state == ST_LOAD_DEN) && (limb_index == 3'd7);
        rsp_valid = state == ST_EMIT;
        rsp_limb = response_limb;
        rsp_limb_index = response_limb_index;
        rsp_last = response_limb_index == 3'd7;

        request_numerator_limb =
            select_request_limb(req_numerator, limb_index);
        request_denominator_limb =
            select_request_limb(req_denominator, limb_index);
        selected_request_limb = (state == ST_LOAD_NUM)
            ? request_numerator_limb : request_denominator_limb;
        selected_request_negative = (state == ST_LOAD_NUM)
            ? numerator_negative : denominator_negative;
        conversion_sum = {1'b0, ~selected_request_limb} +
                         {{16{1'b0}}, conversion_carry};
        converted_request_limb = selected_request_negative
            ? conversion_sum[15:0] : selected_request_limb;

        numerator_bit_offset = bit_index - {2'd0, fraction_bits};
        // Carry-out is the inverse of the next borrow for
        // remainder_limb - denominator_limb - subtract_borrow.
        subtract_sum = {1'b0, remainder_limb} +
                       {1'b0, ~memory_read_data} +
                       {{16{1'b0}}, ~subtract_borrow};
        sign_sum = {1'b0, ~memory_read_data} +
                   {{16{1'b0}}, sign_carry};

        memory_read_enable = 1'b0;
        memory_read_address = REM_BASE + {5'd0, limb_index};
        case (state)
            ST_NUM_REQ: begin
                if ((bit_index >= {2'd0, fraction_bits}) &&
                    (numerator_bit_offset < 8'd128)) begin
                    memory_read_enable = 1'b1;
                    memory_read_address = NUM_BASE +
                        {5'd0, numerator_bit_offset[6:4]};
                end
            end
            ST_SHIFT_REQ, ST_SUB_REM_REQ:
                memory_read_enable = 1'b1;
            ST_SUB_DEN_REQ: begin
                memory_read_enable = 1'b1;
                memory_read_address = DEN_BASE + {5'd0, limb_index};
            end
            ST_COPY_REQ: begin
                memory_read_enable = 1'b1;
                memory_read_address = DIFF_BASE + {5'd0, limb_index};
            end
            ST_EMIT_REQ: begin
                memory_read_enable = !zero_result;
                memory_read_address = QUOT_BASE +
                    {5'd0, response_limb_index};
            end
            default: begin end
        endcase

        memory_write_enable = 1'b0;
        memory_write_address = NUM_BASE + {5'd0, limb_index};
        memory_write_data = 16'd0;
        case (state)
            ST_LOAD_NUM, ST_LOAD_DEN: begin
                memory_write_enable = req_valid;
                memory_write_address =
                    ((state == ST_LOAD_NUM) ? NUM_BASE : DEN_BASE) +
                    {5'd0, limb_index};
                memory_write_data = converted_request_limb;
            end
            ST_CLEAR: begin
                memory_write_enable = 1'b1;
                memory_write_address = REM_BASE + {5'd0, limb_index};
            end
            ST_SHIFT_WRITE: begin
                memory_write_enable = 1'b1;
                memory_write_address = REM_BASE + {5'd0, limb_index};
                memory_write_data = {memory_read_data[14:0], shift_carry};
            end
            ST_SUB_WRITE: begin
                memory_write_enable = 1'b1;
                memory_write_address = DIFF_BASE + {5'd0, limb_index};
                memory_write_data = subtract_sum[15:0];
            end
            ST_COPY_WRITE: begin
                memory_write_enable = 1'b1;
                memory_write_address = REM_BASE + {5'd0, limb_index};
                memory_write_data = memory_read_data;
            end
            ST_FINISH_BIT: begin
                if ((bit_index < 8'd128) &&
                    (bit_index[3:0] == 4'd0)) begin
                    memory_write_enable = 1'b1;
                    memory_write_address = QUOT_BASE +
                        {5'd0, bit_index[6:4]};
                    memory_write_data = quotient_with_bit;
                end
            end
            default: begin end
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= ST_IDLE;
            limb_index <= 3'd0;
            bit_index <= 8'd0;
            fraction_bits <= 6'd0;
            numerator_negative <= 1'b0;
            denominator_negative <= 1'b0;
            result_negative <= 1'b0;
            conversion_carry <= 1'b0;
            denominator_nonzero <= 1'b0;
            shift_carry <= 1'b0;
            subtract_borrow <= 1'b0;
            remainder_limb <= 16'd0;
            quotient_bit <= 1'b0;
            quotient_partial <= 15'd0;
            sign_carry <= 1'b0;
            zero_result <= 1'b0;
            response_limb <= 16'd0;
            response_limb_index <= 3'd0;
            rsp_divide_by_zero <= 1'b0;
            rsp_invariant_error <= 1'b0;
        end else begin
            case (state)
                ST_IDLE: begin
                    if (req_valid) begin
                        limb_index <= 3'd0;
                        numerator_negative <= req_numerator[127];
                        denominator_negative <= req_denominator[127];
                        result_negative <= req_numerator[127] ^
                                           req_denominator[127];
                        conversion_carry <= req_numerator[127];
                        denominator_nonzero <= 1'b0;
                        rsp_divide_by_zero <= 1'b0;
                        rsp_invariant_error <= 1'b0;
                        state <= ST_LOAD_NUM;
                    end
                end

                ST_LOAD_NUM: begin
                    if (req_valid) begin
                        if (numerator_negative)
                            conversion_carry <= conversion_sum[16];
                        if (limb_index == 3'd7) begin
                            limb_index <= 3'd0;
                            conversion_carry <= denominator_negative;
                            state <= ST_LOAD_DEN;
                        end else begin
                            limb_index <= limb_index + 3'd1;
                        end
                    end
                end

                ST_LOAD_DEN: begin
                    if (req_valid) begin
                        if (denominator_negative)
                            conversion_carry <= conversion_sum[16];
                        denominator_nonzero <= denominator_nonzero |
                            (converted_request_limb != 16'd0);
                        if (limb_index == 3'd7) begin
                            if (!(denominator_nonzero |
                                  (converted_request_limb != 16'd0))) begin
                                rsp_divide_by_zero <= 1'b1;
                                zero_result <= 1'b1;
                                response_limb <= 16'd0;
                                response_limb_index <= 3'd0;
                                state <= ST_EMIT;
                            end else begin
                                limb_index <= 3'd0;
                                bit_index <= 8'd127 +
                                             {2'd0, req_fraction_bits};
                                fraction_bits <= req_fraction_bits;
                                quotient_partial <= 15'd0;
                                zero_result <= 1'b0;
                                state <= ST_CLEAR;
                            end
                        end else begin
                            limb_index <= limb_index + 3'd1;
                        end
                    end
                end

                ST_CLEAR: begin
                    if (limb_index == 3'd7) begin
                        limb_index <= 3'd0;
                        state <= ST_NUM_REQ;
                    end else begin
                        limb_index <= limb_index + 3'd1;
                    end
                end

                ST_NUM_REQ: begin
                    limb_index <= 3'd0;
                    if ((bit_index >= {2'd0, fraction_bits}) &&
                        (numerator_bit_offset < 8'd128)) begin
                        state <= ST_NUM_CAPTURE;
                    end else begin
                        shift_carry <= 1'b0;
                        state <= ST_SHIFT_REQ;
                    end
                end

                ST_NUM_CAPTURE: begin
                    shift_carry <=
                        memory_read_data[numerator_bit_offset[3:0]];
                    state <= ST_SHIFT_REQ;
                end

                ST_SHIFT_REQ:
                    state <= ST_SHIFT_WRITE;

                ST_SHIFT_WRITE: begin
                    shift_carry <= memory_read_data[15];
                    if (limb_index == 3'd7) begin
                        limb_index <= 3'd0;
                        subtract_borrow <= 1'b0;
                        state <= ST_SUB_REM_REQ;
                    end else begin
                        limb_index <= limb_index + 3'd1;
                        state <= ST_SHIFT_REQ;
                    end
                end

                ST_SUB_REM_REQ:
                    state <= ST_SUB_DEN_REQ;

                ST_SUB_DEN_REQ: begin
                    remainder_limb <= memory_read_data;
                    state <= ST_SUB_WRITE;
                end

                ST_SUB_WRITE: begin
                    subtract_borrow <= ~subtract_sum[16];
                    if (limb_index == 3'd7) begin
                        limb_index <= 3'd0;
                        subtract_borrow <= 1'b0;
                        quotient_bit <= subtract_sum[16];
                        if (subtract_sum[16])
                            state <= ST_COPY_REQ;
                        else
                            state <= ST_FINISH_BIT;
                    end else begin
                        limb_index <= limb_index + 3'd1;
                        state <= ST_SUB_REM_REQ;
                    end
                end

                ST_COPY_REQ:
                    state <= ST_COPY_WRITE;

                ST_COPY_WRITE: begin
                    if (limb_index == 3'd7) begin
                        limb_index <= 3'd0;
                        state <= ST_FINISH_BIT;
                    end else begin
                        limb_index <= limb_index + 3'd1;
                        state <= ST_COPY_REQ;
                    end
                end

                ST_FINISH_BIT: begin
                    if (bit_index < 8'd128) begin
                        quotient_partial <= quotient_with_bit[14:0];
                    end
                    if (bit_index == 8'd0) begin
                        response_limb_index <= 3'd0;
                        sign_carry <= result_negative;
                        zero_result <= 1'b0;
                        state <= ST_EMIT_REQ;
                    end else begin
                        bit_index <= bit_index - 8'd1;
                        state <= ST_NUM_REQ;
                    end
                end

                ST_EMIT_REQ: begin
                    if (zero_result) begin
                        response_limb <= 16'd0;
                        state <= ST_EMIT;
                    end else begin
                        state <= ST_EMIT_CAPTURE;
                    end
                end

                ST_EMIT_CAPTURE: begin
                    if (result_negative) begin
                        response_limb <= sign_sum[15:0];
                        sign_carry <= sign_sum[16];
                    end else begin
                        response_limb <= memory_read_data;
                    end
                    state <= ST_EMIT;
                end

                ST_EMIT: begin
                    if (rsp_valid && rsp_ready) begin
                        if (rsp_last) begin
                            state <= ST_IDLE;
                        end else begin
                            response_limb_index <=
                                response_limb_index + 3'd1;
                            if (zero_result) begin
                                response_limb <= 16'd0;
                            end else begin
                                state <= ST_EMIT_REQ;
                            end
                        end
                    end
                end

                default: state <= ST_IDLE;
            endcase
        end
    end

endmodule

`default_nettype wire
