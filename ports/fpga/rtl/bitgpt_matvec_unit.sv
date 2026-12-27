// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The BitLinear matrix-vector unit: bitlinear()'s ternary accumulation and
// scale product (bitgpt_model.h steps 6 and 7) followed by the bias, ReLU and
// residual that forward_token() applies to the rows, for one weight tensor of
// `outn` rows over the `in` (32 or 128) quantized activations the quantizer
// left in arena Q, with the `scale` it computed.  Per row o:
//
//   acc = sum_i xq[i] * w[o][i]      exact int32 wrap, in the pinned
//                                    bitgpt_ternary_accumulator, one packed
//                                    code and one int8 activation per cycle
//   y   = low 64 bits of acc * scale fp_w_to_i64(fp_w_muls((int64_t)acc, scale)):
//                                    32 serial shift-and-add steps over the bits
//                                    of acc, the sign bit subtracting
//   y  += bias[o]                    if bias_en (wrapping; footprint word
//                                    bias_base + o)
//   y   = y < 0 ? 0 : y              if relu (forward_token's tmp > 0 ? tmp : 0)
//   y  += A[dst_base + o]            if residual (wrapping; forward_token's
//                                    x[i] += y[i], in place)
//   (S if dst_is_s else A)[dst_base + o] = y
//
// The weights are the image's packed ternary rows (IMAGE.md): value i of row o
// is footprint word w_base + o * (in / 32) + i / 32, bits
// [2 * (i % 32) + 1 : 2 * (i % 32)]; 00 = 0, 01 = +1, 10 = -1, 11 invalid.  A
// row is fetched whole (one or four words), then streamed to the accumulator
// two bits per cycle in lockstep with the Q read.  An invalid code anywhere in
// a row raises FAULT_TERNARY (4) and ends the command before that row is
// written; earlier rows stay written and rows_done says how many.  FAULT_SHAPE
// (3) covers in_log2 other than 5 or 7, outn == 0, a destination window that
// leaves its arena, and residual into S.  A footprint bound is the adapter's
// fault, which the engine reports as FAULT_MEMORY.  One 64-bit operation per
// cycle; every memory word is captured in a register before it is used.
module bitgpt_matvec_unit (
    input  wire          clk,
    input  wire          rst_n,
    input  wire          start,
    output logic         busy,
    output logic         done,
    output logic         fault,
    output logic [3:0]   fault_code,
    // configuration, held by the engine while busy
    input  wire  [3:0]   cfg_in_log2,
    input  wire  [7:0]   cfg_outn,
    input  wire          cfg_bias_en,
    input  wire          cfg_relu,
    input  wire          cfg_residual,
    input  wire          cfg_dst_is_s,
    input  wire  [8:0]   cfg_dst_base,
    input  wire  [13:0]  cfg_w_base,
    input  wire  [13:0]  cfg_bias_base,
    input  wire  [63:0]  cfg_scale,
    // results
    output logic [63:0]  last_y,
    output logic [31:0]  last_acc,
    output logic [7:0]   rows_done,
    // arena Q (quantized activations), registered read
    output logic [6:0]   q_rd_addr,
    input  wire  [7:0]   q_rd_data,
    // arena A read (the residual), registered read
    output logic [8:0]   a_rd_addr,
    input  wire  [63:0]  a_rd_data,
    // destination write (A or S, the engine steers by cfg_dst_is_s)
    output logic         wr_en,
    output logic [8:0]   wr_addr,
    output logic [63:0]  wr_data,
    // footprint memory (weights, bias), read only
    output logic         mem_req_valid,
    input  wire          mem_req_ready,
    output logic [13:0]  mem_req_address,
    input  wire          mem_rsp_valid,
    input  wire  [63:0]  mem_rsp_data
);

    localparam [3:0] FAULT_SHAPE = 4'd3;
    localparam [3:0] FAULT_TERNARY = 4'd4;

    typedef enum logic [4:0] {
        S_IDLE, S_CHECK, S_W_REQ, S_W_WAIT, S_STREAM, S_ACC_WAIT, S_MUL,
        S_BIAS_REQ, S_BIAS_WAIT, S_BIAS_ADD, S_RELU, S_RES_ADDR, S_RES_DATA,
        S_RES_ADD, S_WRITE, S_NEXT, S_DONE
    } state_t;
    state_t state;

    logic [7:0]   row;         // o
    logic [7:0]   idx;         // i within the row
    logic [1:0]   wi;          // word within the row being fetched
    logic [13:0]  w_addr;      // next footprint word of the weights
    logic [255:0] wrow;        // the row's codes, consumed two bits per cycle
    logic         push_valid, push_start, push_last;
    logic [1:0]   push_code;
    logic [31:0]  acc;         // the row's accumulator, consumed one bit per step
    logic [63:0]  sh;          // scale << step
    logic [4:0]   mstep;
    logic [63:0]  y, tmp;

    wire        wide = (cfg_in_log2 == 4'd7);
    wire [7:0]  last_idx = wide ? 8'd127 : 8'd31;
    wire [1:0]  last_word = wide ? 2'd3 : 2'd0;
    wire [9:0]  dst_end = {1'b0, cfg_dst_base} + {2'b0, cfg_outn};
    wire        shape_ok = ((cfg_in_log2 == 4'd5) || wide) && (cfg_outn != 8'd0) &&
                           (cfg_dst_is_s ? (dst_end <= 10'd64) : (dst_end <= 10'd512)) &&
                           !(cfg_residual && cfg_dst_is_s);
    wire [8:0]  dst_addr = cfg_dst_base + {1'b0, row};

    // The pinned accumulator.  in_ready is !result_valid, and the result is
    // always drained (S_ACC_WAIT) before the next row's first push, so every
    // push is accepted the cycle it is presented.
    logic               acc_in_ready;
    logic               acc_result_valid;
    logic signed [31:0] acc_result;
    logic               acc_invalid;
    bitgpt_ternary_accumulator ternary (
        .clk(clk), .rst_n(rst_n),
        .in_valid(push_valid), .in_ready(acc_in_ready),
        .in_start(push_start), .in_last(push_last), .in_code(push_code),
        .in_activation(q_rd_data),
        .result_valid(acc_result_valid), .result_ready(state == S_ACC_WAIT),
        .result(acc_result), .invalid_code(acc_invalid));

    assign busy = (state != S_IDLE);
    assign q_rd_addr = idx[6:0];
    assign a_rd_addr = dst_addr;
    assign mem_req_valid = (state == S_W_REQ) || (state == S_BIAS_REQ);
    assign mem_req_address = (state == S_BIAS_REQ) ? (cfg_bias_base + {6'd0, row}) : w_addr;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= S_IDLE;
            done <= 1'b0;
            fault <= 1'b0;
            fault_code <= 4'd0;
            row <= 8'd0;
            idx <= 8'd0;
            wi <= 2'd0;
            w_addr <= 14'd0;
            wrow <= 256'd0;
            push_valid <= 1'b0;
            push_start <= 1'b0;
            push_last <= 1'b0;
            push_code <= 2'd0;
            acc <= 32'd0;
            sh <= 64'd0;
            mstep <= 5'd0;
            y <= 64'd0;
            tmp <= 64'd0;
            last_y <= 64'd0;
            last_acc <= 32'd0;
            rows_done <= 8'd0;
            wr_en <= 1'b0;
            wr_addr <= 9'd0;
            wr_data <= 64'd0;
        end else begin
            done <= 1'b0;
            push_valid <= 1'b0;
            wr_en <= 1'b0;
            case (state)
                S_IDLE: if (start) begin
                    fault <= 1'b0;
                    fault_code <= 4'd0;
                    row <= 8'd0;
                    rows_done <= 8'd0;
                    w_addr <= cfg_w_base;
                    state <= S_CHECK;
                end
                S_CHECK: begin
                    if (!shape_ok) begin
                        fault <= 1'b1;
                        fault_code <= FAULT_SHAPE;
                        state <= S_DONE;
                    end else begin
                        wi <= 2'd0;
                        state <= S_W_REQ;
                    end
                end
                // fetch the row's words
                S_W_REQ: if (mem_req_ready) state <= S_W_WAIT;
                S_W_WAIT: if (mem_rsp_valid) begin
                    case (wi)
                        2'd0: wrow[63:0] <= mem_rsp_data;
                        2'd1: wrow[127:64] <= mem_rsp_data;
                        2'd2: wrow[191:128] <= mem_rsp_data;
                        default: wrow[255:192] <= mem_rsp_data;
                    endcase
                    w_addr <= w_addr + 14'd1;
                    if (wi == last_word) begin
                        idx <= 8'd0;
                        state <= S_STREAM;
                    end else begin
                        wi <= wi + 2'd1;
                        state <= S_W_REQ;
                    end
                end
                // stream code i with xq[i]: the Q read of address i lands the
                // cycle after, exactly when the registered push presents code i
                S_STREAM: begin
                    push_valid <= 1'b1;
                    push_code <= wrow[1:0];
                    push_start <= (idx == 8'd0);
                    push_last <= (idx == last_idx);
                    wrow <= {2'b00, wrow[255:2]};
                    idx <= idx + 8'd1;
                    if (idx == last_idx) state <= S_ACC_WAIT;
                end
                S_ACC_WAIT: if (acc_result_valid) begin
                    acc <= acc_result;
                    last_acc <= acc_result;
                    if (acc_invalid) begin
                        fault <= 1'b1;
                        fault_code <= FAULT_TERNARY;
                        state <= S_DONE;
                    end else begin
                        y <= 64'd0;
                        sh <= cfg_scale;
                        mstep <= 5'd0;
                        state <= S_MUL;
                    end
                end
                // y = low 64 bits of (int64_t)acc * scale, one bit of acc per
                // cycle; bit 31 is the two's-complement sign and subtracts
                S_MUL: begin
                    if (acc[0]) y <= (mstep == 5'd31) ? (y - sh) : (y + sh);
                    acc <= {1'b0, acc[31:1]};
                    sh <= {sh[62:0], 1'b0};
                    mstep <= mstep + 5'd1;
                    if (mstep == 5'd31) state <= cfg_bias_en ? S_BIAS_REQ : S_RELU;
                end
                S_BIAS_REQ: if (mem_req_ready) state <= S_BIAS_WAIT;
                S_BIAS_WAIT: if (mem_rsp_valid) begin
                    tmp <= mem_rsp_data;
                    state <= S_BIAS_ADD;
                end
                S_BIAS_ADD: begin
                    y <= y + tmp;
                    state <= S_RELU;
                end
                S_RELU: begin
                    if (cfg_relu && y[63]) y <= 64'd0;
                    state <= cfg_residual ? S_RES_ADDR : S_WRITE;
                end
                S_RES_ADDR: state <= S_RES_DATA;
                S_RES_DATA: begin
                    tmp <= a_rd_data;
                    state <= S_RES_ADD;
                end
                S_RES_ADD: begin
                    y <= y + tmp;
                    state <= S_WRITE;
                end
                S_WRITE: begin
                    wr_en <= 1'b1;
                    wr_addr <= dst_addr;
                    wr_data <= y;
                    last_y <= y;
                    row <= row + 8'd1;
                    rows_done <= row + 8'd1;
                    state <= S_NEXT;
                end
                S_NEXT: begin
                    if (row == cfg_outn) state <= S_DONE;
                    else begin
                        wi <= 2'd0;
                        state <= S_W_REQ;
                    end
                end
                S_DONE: begin
                    done <= 1'b1;
                    state <= S_IDLE;
                end
                default: state <= S_IDLE;
            endcase
        end
    end

endmodule

`default_nettype wire
