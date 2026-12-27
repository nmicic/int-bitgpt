// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// BitLinear activation quantizer, steps 2 to 5 of bitgpt_model.h's bitlinear()
// (ORACLE_SEMANTICS.md, "Quantizer"), over n = 2^n_log2 normalized words in
// arena N:
//   amax  = max(AMAX_MIN, |xn[i]|) under a signed compare; fp_abs wraps at
//           INT64_MIN and that element therefore never wins;
//   s     = fp_div(127 * FP_ONE, amax): the lane's exact wide quotient
//           narrowed to 64 bits, which is zero at nine amax values and
//           INT64_MIN at 127 * 2^33;
//   xq[i] = clamp(round_to_int(fp_mul(xn[i], s))) written to arena Q;
//   scale = fp_div(beta, s), a division by zero when s == 0.  The oracle has
//           no defined result there, so the unit reports a fault and the
//           engine turns it into ERR_INTERNAL.
// amax, s and scale stay readable after done; the matvec unit consumes scale.
module bitgpt_quantizer_unit (
    input  wire          clk,
    input  wire          rst_n,
    input  wire          start,
    output logic         busy,
    output logic         done,
    output logic         fault,
    output logic [3:0]   fault_code,
    input  wire  [3:0]   cfg_n_log2,
    input  wire  [63:0]  cfg_beta,
    output logic [63:0]  amax,
    output logic [63:0]  s,
    output logic [63:0]  scale,
    // arena N read (registered)
    output logic [6:0]   n_rd_addr,
    input  wire  [63:0]  n_rd_data,
    // arena Q write
    output logic         q_wr_en,
    output logic [6:0]   q_wr_addr,
    output logic [7:0]   q_wr_data,
    // arithmetic lane
    output logic         lane_req_valid,
    input  wire          lane_req_ready,
    output logic [2:0]   lane_req_op,
    output logic [127:0] lane_req_a,
    output logic [127:0] lane_req_b,
    input  wire          lane_done,
    input  wire  [127:0] lane_result,
    input  wire          lane_divide_by_zero,
    input  wire          lane_internal_error
);
    localparam [2:0] OP_FP_MUL = 3'd0;
    localparam [2:0] OP_FP_DIV = 3'd2;
    localparam [63:0] AMAX_MIN = 64'd2814749767;          // FP_ONE / 100000
    localparam [63:0] QMAX_FP = 64'h007F_0000_0000_0000;  // 127 * FP_ONE
    localparam [3:0] FAULT_LANE = 4'd1;
    localparam [3:0] FAULT_DIV0 = 4'd2;
    localparam [3:0] FAULT_SHAPE = 4'd3;

    typedef enum logic [3:0] {
        S_IDLE, S_AMAX_ADDR, S_AMAX_DATA, S_AMAX_CMP, S_S_REQ, S_S_WAIT, S_Q_ADDR, S_Q_DATA, S_Q_REQ, S_Q_WAIT,
        S_Q_ROUND, S_SCALE_REQ, S_SCALE_WAIT, S_DONE
    } state_t;

    state_t state;
    logic [7:0]  i;
    logic [7:0]  last_index;
    logic [63:0] xn;
    logic [63:0] beta;
    logic [63:0] abs_data;   // |xn[i]|, registered: the block RAM output feeds one
                             // carry chain per cycle, the compare runs from a flop
    logic signed [7:0] code;

    function automatic logic [127:0] sext(input logic [63:0] x);
        sext = {{64{x[63]}}, x};
    endfunction

    // The product is rounded and clamped in the two cycles after the lane
    // delivers it; the code is written to arena Q from S_Q_ROUND.
    logic code_valid;
    bitgpt_round_clamp rounder (
        .clk(clk),
        .rst_n(rst_n),
        .in_valid((state == S_Q_WAIT) && lane_done),
        .value(lane_result[63:0]),
        .out_valid(code_valid),
        .code(code)
    );

    always_comb begin
        n_rd_addr = i[6:0];
        q_wr_en = (state == S_Q_ROUND) && code_valid;
        q_wr_addr = i[6:0];
        q_wr_data = code;
        lane_req_valid = (state == S_S_REQ) || (state == S_Q_REQ) || (state == S_SCALE_REQ);
        lane_req_op = OP_FP_MUL;
        lane_req_a = sext(xn);
        lane_req_b = sext(s);
        case (state)
            S_S_REQ: begin lane_req_op = OP_FP_DIV; lane_req_a = sext(QMAX_FP); lane_req_b = sext(amax); end
            S_SCALE_REQ: begin lane_req_op = OP_FP_DIV; lane_req_a = sext(beta); lane_req_b = sext(s); end
            default: ;
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= S_IDLE;
            busy <= 1'b0;
            done <= 1'b0;
            fault <= 1'b0;
            fault_code <= 4'd0;
            amax <= 64'd0;
            abs_data <= 64'd0;
            s <= 64'd0;
            scale <= 64'd0;
            i <= 8'd0;
            last_index <= 8'd0;
            xn <= 64'd0;
            beta <= 64'd0;
        end else begin
            done <= 1'b0;
            case (state)
                S_IDLE: begin
                    if (start) begin
                        busy <= 1'b1;
                        fault <= 1'b0;
                        fault_code <= 4'd0;
                        beta <= cfg_beta;
                        amax <= AMAX_MIN;
                        i <= 8'd0;
                        last_index <= (cfg_n_log2 == 4'd7) ? 8'd127 : 8'd31;
                        if (cfg_n_log2 != 4'd5 && cfg_n_log2 != 4'd7) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_SHAPE;
                            state <= S_DONE;
                        end else begin
                            state <= S_AMAX_ADDR;
                        end
                    end
                end
                S_AMAX_ADDR: state <= S_AMAX_DATA;
                S_AMAX_DATA: begin
                    abs_data <= n_rd_data[63] ? (~n_rd_data + 64'd1) : n_rd_data;
                    state <= S_AMAX_CMP;
                end
                S_AMAX_CMP: begin
                    if ($signed(abs_data) > $signed(amax)) amax <= abs_data;
                    if (i == last_index) begin
                        i <= 8'd0;
                        state <= S_S_REQ;
                    end else begin
                        i <= i + 8'd1;
                        state <= S_AMAX_ADDR;
                    end
                end
                S_S_REQ: if (lane_req_ready) state <= S_S_WAIT;
                S_S_WAIT: begin
                    if (lane_done) begin
                        s <= lane_result[63:0];
                        if (lane_internal_error || lane_divide_by_zero) begin
                            fault <= 1'b1;
                            fault_code <= lane_divide_by_zero ? FAULT_DIV0 : FAULT_LANE;
                            state <= S_DONE;
                        end else begin
                            state <= S_Q_ADDR;
                        end
                    end
                end
                S_Q_ADDR: state <= S_Q_DATA;
                S_Q_DATA: begin
                    xn <= n_rd_data;
                    state <= S_Q_REQ;
                end
                S_Q_REQ: if (lane_req_ready) state <= S_Q_WAIT;
                S_Q_WAIT: begin
                    if (lane_done) begin
                        if (lane_internal_error || lane_divide_by_zero) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else begin
                            state <= S_Q_ROUND;
                        end
                    end
                end
                S_Q_ROUND: begin
                    // xq[i] is written this cycle through q_wr_en
                    if (code_valid) begin
                        if (i == last_index) begin
                            i <= 8'd0;
                            state <= S_SCALE_REQ;
                        end else begin
                            i <= i + 8'd1;
                            state <= S_Q_ADDR;
                        end
                    end
                end
                S_SCALE_REQ: if (lane_req_ready) state <= S_SCALE_WAIT;
                S_SCALE_WAIT: begin
                    if (lane_done) begin
                        scale <= lane_result[63:0];
                        if (lane_divide_by_zero) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_DIV0;
                        end else if (lane_internal_error) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                        end
                        state <= S_DONE;
                    end
                end
                S_DONE: begin
                    busy <= 1'b0;
                    done <= 1'b1;
                    state <= S_IDLE;
                end
                default: state <= S_IDLE;
            endcase
        end
    end
endmodule

`default_nettype wire
