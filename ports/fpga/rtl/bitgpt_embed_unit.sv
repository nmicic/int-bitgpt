// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Token embedding exactly as bitgpt_model.h begins forward_token: x[d] =
// tok_emb[tok][d] + sig_emb[sig][d] + seg_emb[seg][d] in wrapping 64-bit
// arithmetic, the three tables read from the footprint (words 1169 + tok*32,
// 1713 + sig*32, 1873 + seg*32; MEMORY.md) and x written to arena A at 0..31.
// Shape fault (3) for tok > 16, sig > 4 or seg > 4, raised before any write.
// The unit owns one arena A write port and the footprint read port while busy.
module bitgpt_embed_unit (
    input  wire          clk,
    input  wire          rst_n,
    input  wire          start,
    output logic         busy,
    output logic         done,
    output logic         fault,
    output logic [3:0]   fault_code,
    input  wire  [4:0]   cfg_tok,
    input  wire  [2:0]   cfg_sig,
    input  wire  [2:0]   cfg_seg,
    output logic [63:0]  last_x,
    // arena A write
    output logic         a_wr_en,
    output logic [8:0]   a_wr_addr,
    output logic [63:0]  a_wr_data,
    // footprint memory read
    output logic         mem_req_valid,
    input  wire          mem_req_ready,
    output logic [13:0]  mem_req_address,
    input  wire          mem_rsp_valid,
    input  wire  [63:0]  mem_rsp_data
);
    localparam [13:0] TOK_EMB = 14'd1169;
    localparam [13:0] SIG_EMB = 14'd1713;
    localparam [13:0] SEG_EMB = 14'd1873;
    localparam [3:0]  FAULT_SHAPE = 4'd3;

    typedef enum logic [3:0] {
        S_IDLE, S_CHECK,
        S_TOK_REQ, S_TOK_WAIT, S_SIG_REQ, S_SIG_WAIT, S_SEG_REQ, S_SEG_WAIT,
        S_WRITE, S_DONE
    } state_t;
    state_t state;

    logic [4:0]  tok;
    logic [2:0]  sig, seg;
    logic [4:0]  d;
    logic [63:0] acc;

    wire [13:0] d14 = {9'd0, d};
    wire [13:0] tok_addr = TOK_EMB + {4'd0, tok, 5'd0} + d14;
    wire [13:0] sig_addr = SIG_EMB + {6'd0, sig, 5'd0} + d14;
    wire [13:0] seg_addr = SEG_EMB + {6'd0, seg, 5'd0} + d14;

    assign busy = (state != S_IDLE);
    assign a_wr_en = (state == S_WRITE);
    assign a_wr_addr = {4'd0, d};
    assign a_wr_data = acc;
    assign mem_req_valid = (state == S_TOK_REQ) || (state == S_SIG_REQ) || (state == S_SEG_REQ);
    assign mem_req_address = (state == S_TOK_REQ) ? tok_addr :
                             (state == S_SIG_REQ) ? sig_addr : seg_addr;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= S_IDLE;
            done <= 1'b0;
            fault <= 1'b0;
            fault_code <= 4'd0;
            last_x <= 64'd0;
            tok <= 5'd0;
            sig <= 3'd0;
            seg <= 3'd0;
            d <= 5'd0;
            acc <= 64'd0;
        end else begin
            done <= 1'b0;
            case (state)
                S_IDLE: begin
                    if (start) begin
                        fault <= 1'b0;
                        fault_code <= 4'd0;
                        tok <= cfg_tok;
                        sig <= cfg_sig;
                        seg <= cfg_seg;
                        d <= 5'd0;
                        state <= S_CHECK;
                    end
                end
                S_CHECK: begin
                    if (tok > 5'd16 || sig > 3'd4 || seg > 3'd4) begin
                        fault <= 1'b1;
                        fault_code <= FAULT_SHAPE;
                        state <= S_DONE;
                    end else begin
                        state <= S_TOK_REQ;
                    end
                end
                S_TOK_REQ: if (mem_req_ready) state <= S_TOK_WAIT;
                S_TOK_WAIT: begin
                    if (mem_rsp_valid) begin
                        acc <= mem_rsp_data;
                        state <= S_SIG_REQ;
                    end
                end
                S_SIG_REQ: if (mem_req_ready) state <= S_SIG_WAIT;
                S_SIG_WAIT: begin
                    if (mem_rsp_valid) begin
                        acc <= acc + mem_rsp_data;
                        state <= S_SEG_REQ;
                    end
                end
                S_SEG_REQ: if (mem_req_ready) state <= S_SEG_WAIT;
                S_SEG_WAIT: begin
                    if (mem_rsp_valid) begin
                        acc <= acc + mem_rsp_data;
                        state <= S_WRITE;
                    end
                end
                S_WRITE: begin
                    last_x <= acc;
                    if (d == 5'd31) begin
                        state <= S_DONE;
                    end else begin
                        d <= d + 5'd1;
                        state <= S_TOK_REQ;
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
