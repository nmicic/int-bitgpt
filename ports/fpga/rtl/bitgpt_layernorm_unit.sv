// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// LayerNorm exactly as bitgpt_model.h computes it (ORACLE_SEMANTICS.md,
// "LayerNorm", seven steps), over n = 2^n_log2 Q16.48 words held in arena A.
//
//   1. 128-bit signed sum of the elements;
//   2. mean = low 64 bits of trunc(sum / n).  Division by the power of two is
//      exact optimization O2 (ARCHITECTURE.md): add n-1 when the sum is
//      negative, then arithmetic-shift, which equals truncation toward zero;
//   3. d = x - mean in wrapping 64-bit arithmetic;
//   4. 128-bit sum of the unshifted 128-bit squares (lane OP_WIDE_MUL);
//   5. var = low 64 bits of asr48(trunc(ss / n)), the narrowing that wraps;
//   6. arg = var + EPS as a wrapping 64-bit add;
//   7. inv = fp_inv_sqrt(arg) (lane OP_INV_SQRT; nonpositive arg gives zero and
//      raises `degenerate`, the LN_DEGENERATE report, not a fault); then per
//      element v = fp_mul(d, inv) and, with the affine form, fp_mul(v, g) + b
//      where g and b are read from the footprint memory.
//
// Only n_log2 = 5 and 7 are legal (the model's 32 and 128); anything else is
// a shape fault.  The unit owns its arena A read port, one arena write port
// (routed to arena A or N by the engine according to dst_is_n), the footprint
// read port and the lane while `busy`.
module bitgpt_layernorm_unit (
    input  wire          clk,
    input  wire          rst_n,
    input  wire          start,
    output logic         busy,
    output logic         done,
    output logic         fault,
    output logic [3:0]   fault_code,
    output logic         degenerate,
    input  wire  [3:0]   cfg_n_log2,
    input  wire  [8:0]   cfg_src_base,
    input  wire          cfg_dst_is_n,
    input  wire  [8:0]   cfg_dst_base,
    input  wire          cfg_affine,
    input  wire  [13:0]  cfg_gain_base,
    input  wire  [13:0]  cfg_bias_base,
    // arena A read (registered, data valid the cycle after the address)
    output logic [8:0]   a_rd_addr,
    input  wire  [63:0]  a_rd_data,
    // destination write (arena A or N)
    output logic         wr_en,
    output logic [8:0]   wr_addr,
    output logic [63:0]  wr_data,
    // footprint memory read
    output logic         mem_req_valid,
    input  wire          mem_req_ready,
    output logic [13:0]  mem_req_address,
    input  wire          mem_rsp_valid,
    input  wire  [63:0]  mem_rsp_data,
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
    localparam [2:0] OP_FP_MUL   = 3'd0;
    localparam [2:0] OP_WIDE_MUL = 3'd1;
    localparam [2:0] OP_INV_SQRT = 3'd5;
    localparam [63:0] EPS = 64'd2814749767;   // FP_ONE / 100000
    localparam [3:0] FAULT_LANE = 4'd1;
    localparam [3:0] FAULT_SHAPE = 4'd3;

    typedef enum logic [4:0] {
        S_IDLE, S_SUM_ADDR, S_SUM_DATA, S_MEAN, S_SQ_ADDR, S_SQ_DATA, S_SQ_REQ, S_SQ_WAIT,
        S_VAR, S_INV_REQ, S_INV_WAIT, S_OUT_ADDR, S_OUT_DATA, S_OUT_REQ, S_OUT_WAIT,
        S_GAIN_REQ, S_GAIN_WAIT, S_GMUL_REQ, S_GMUL_WAIT, S_BIAS_REQ, S_BIAS_WAIT,
        S_WRITE, S_DONE
    } state_t;

    state_t state;
    logic [7:0]   i;
    logic [7:0]   last_index;        // n - 1
    logic         wide;              // n_log2 == 7
    logic [127:0] sum;
    logic [127:0] ss;
    logic [63:0]  mean;
    logic [63:0]  d;
    logic [63:0]  arg;     // var + EPS, registered so the 128-bit sum-of-squares chain
                           // never feeds the lane's operand mux in one cycle
    logic [63:0]  inv;
    logic [63:0]  v;
    logic [63:0]  g;
    logic [3:0]   n_log2;
    logic [8:0]   src_base;
    logic         dst_is_n;
    logic [8:0]   dst_base;
    logic         affine;
    logic [13:0]  gain_base;
    logic [13:0]  bias_base;

    // O2: truncating division by n as bias-and-shift on the 128-bit value.
    logic [127:0] sum_q;
    logic [127:0] ss_q;
    logic [63:0]  mean_next;
    logic [63:0]  var_next;
    logic [63:0]  arg_next;
    always_comb begin
        sum_q = sum + (sum[127] ? {120'd0, last_index} : 128'd0);
        ss_q  = ss  + (ss[127]  ? {120'd0, last_index} : 128'd0);
        mean_next = wide ? sum_q[70:7] : sum_q[68:5];
        var_next  = wide ? ss_q[118:55] : ss_q[116:53];
        arg_next  = var_next + EPS;
    end

    function automatic logic [127:0] sext(input logic [63:0] x);
        sext = {{64{x[63]}}, x};
    endfunction

    always_comb begin
        a_rd_addr = src_base + {1'b0, i};
        wr_en = (state == S_WRITE);
        wr_addr = dst_base + {1'b0, i};
        wr_data = v;
        mem_req_valid = (state == S_GAIN_REQ) || (state == S_BIAS_REQ);
        mem_req_address = (state == S_GAIN_REQ) ? (gain_base + {6'd0, i}) : (bias_base + {6'd0, i});
        lane_req_valid = (state == S_SQ_REQ) || (state == S_INV_REQ) || (state == S_OUT_REQ) || (state == S_GMUL_REQ);
        lane_req_op = OP_FP_MUL;
        lane_req_a = sext(d);
        lane_req_b = sext(inv);
        case (state)
            S_SQ_REQ: begin lane_req_op = OP_WIDE_MUL; lane_req_a = sext(d); lane_req_b = sext(d); end
            S_INV_REQ: begin lane_req_op = OP_INV_SQRT; lane_req_a = sext(arg); lane_req_b = 128'd0; end
            S_GMUL_REQ: begin lane_req_op = OP_FP_MUL; lane_req_a = sext(v); lane_req_b = sext(g); end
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
            degenerate <= 1'b0;
            i <= 8'd0;
            last_index <= 8'd0;
            wide <= 1'b0;
            sum <= 128'd0;
            ss <= 128'd0;
            mean <= 64'd0;
            arg <= 64'd0;
            d <= 64'd0;
            inv <= 64'd0;
            v <= 64'd0;
            g <= 64'd0;
            n_log2 <= 4'd0;
            src_base <= 9'd0;
            dst_is_n <= 1'b0;
            dst_base <= 9'd0;
            affine <= 1'b0;
            gain_base <= 14'd0;
            bias_base <= 14'd0;
        end else begin
            done <= 1'b0;
            case (state)
                S_IDLE: begin
                    if (start) begin
                        busy <= 1'b1;
                        fault <= 1'b0;
                        fault_code <= 4'd0;
                        degenerate <= 1'b0;
                        n_log2 <= cfg_n_log2;
                        src_base <= cfg_src_base;
                        dst_is_n <= cfg_dst_is_n;
                        dst_base <= cfg_dst_base;
                        affine <= cfg_affine;
                        gain_base <= cfg_gain_base;
                        bias_base <= cfg_bias_base;
                        wide <= (cfg_n_log2 == 4'd7);
                        last_index <= (cfg_n_log2 == 4'd7) ? 8'd127 : 8'd31;
                        i <= 8'd0;
                        sum <= 128'd0;
                        ss <= 128'd0;
                        if (cfg_n_log2 != 4'd5 && cfg_n_log2 != 4'd7) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_SHAPE;
                            state <= S_DONE;
                        end else begin
                            state <= S_SUM_ADDR;
                        end
                    end
                end
                S_SUM_ADDR: state <= S_SUM_DATA;
                S_SUM_DATA: begin
                    sum <= sum + sext(a_rd_data);
                    if (i == last_index) begin
                        i <= 8'd0;
                        state <= S_MEAN;
                    end else begin
                        i <= i + 8'd1;
                        state <= S_SUM_ADDR;
                    end
                end
                S_MEAN: begin
                    mean <= mean_next;
                    state <= S_SQ_ADDR;
                end
                S_SQ_ADDR: state <= S_SQ_DATA;
                S_SQ_DATA: begin
                    d <= a_rd_data - mean;
                    state <= S_SQ_REQ;
                end
                S_SQ_REQ: if (lane_req_ready) state <= S_SQ_WAIT;
                S_SQ_WAIT: begin
                    if (lane_done) begin
                        ss <= ss + lane_result;
                        if (lane_internal_error || lane_divide_by_zero) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else if (i == last_index) begin
                            i <= 8'd0;
                            state <= S_VAR;
                        end else begin
                            i <= i + 8'd1;
                            state <= S_SQ_ADDR;
                        end
                    end
                end
                S_VAR: begin
                    // arg_next is combinational from ss; latch it and the flag
                    // here and request the inverse square root from the register
                    // in the next state.
                    arg <= arg_next;
                    degenerate <= arg_next[63] || (arg_next == 64'd0);
                    state <= S_INV_REQ;
                end
                S_INV_REQ: if (lane_req_ready) state <= S_INV_WAIT;
                S_INV_WAIT: begin
                    if (lane_done) begin
                        inv <= lane_result[63:0];
                        if (lane_internal_error || lane_divide_by_zero) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else begin
                            state <= S_OUT_ADDR;
                        end
                    end
                end
                S_OUT_ADDR: state <= S_OUT_DATA;
                S_OUT_DATA: begin
                    d <= a_rd_data - mean;
                    state <= S_OUT_REQ;
                end
                S_OUT_REQ: if (lane_req_ready) state <= S_OUT_WAIT;
                S_OUT_WAIT: begin
                    if (lane_done) begin
                        v <= lane_result[63:0];
                        if (lane_internal_error || lane_divide_by_zero) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else begin
                            state <= affine ? S_GAIN_REQ : S_WRITE;
                        end
                    end
                end
                S_GAIN_REQ: if (mem_req_ready) state <= S_GAIN_WAIT;
                S_GAIN_WAIT: begin
                    if (mem_rsp_valid) begin
                        g <= mem_rsp_data;
                        state <= S_GMUL_REQ;
                    end
                end
                S_GMUL_REQ: if (lane_req_ready) state <= S_GMUL_WAIT;
                S_GMUL_WAIT: begin
                    if (lane_done) begin
                        v <= lane_result[63:0];
                        if (lane_internal_error || lane_divide_by_zero) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else begin
                            state <= S_BIAS_REQ;
                        end
                    end
                end
                S_BIAS_REQ: if (mem_req_ready) state <= S_BIAS_WAIT;
                S_BIAS_WAIT: begin
                    if (mem_rsp_valid) begin
                        v <= v + mem_rsp_data;
                        state <= S_WRITE;
                    end
                end
                S_WRITE: begin
                    if (i == last_index) begin
                        state <= S_DONE;
                    end else begin
                        i <= i + 8'd1;
                        state <= S_OUT_ADDR;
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
