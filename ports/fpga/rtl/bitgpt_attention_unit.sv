// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// One token's causal attention for one iteration, exactly as bitgpt_model.h
// computes it (ORACLE_SEMANTICS.md, "Attention", "Ring-buffer state").
//
// The unit takes q, k and v of the current token from arena A (qkv at 64:
// q 64..95, k 96..127, v 128..159), stores k and v into the footprint's K/V
// rings at slot t mod 6 of iteration `it` (words 3358 + (it*6 + slot)*32 + d
// and 3934 + ..., MEMORY.md) and, when t == 0, into the OP copies (4510 +
// it*32 + d and 4606 + ...); these are the only footprint writes the engine
// makes outside the debug port.  It then reads every visible key back from the
// footprint, the ring slot of the current token included, so the parity
// vectors prove the stores as well as the arithmetic.
//
// Key set (load-bearing, ORACLE_SEMANTICS.md): the OP copy only when t >= 6,
// then slots j mod 6 for j = max(0, t - 5) .. t; nk = t + 1 for t <= 5 and 7
// for t >= 6.  Per head (two heads of 16): the score of key n is
// fp_mul(sum_d fp_mul(q[d], k[n][d]), ATTN_SCALE) with the sum a wrapping
// 64-bit add of individually rounded products; the scale is the lane's
// fp_mul by 2^46, the value fp_inv_sqrt(fp_from_int(16)) evaluates to (the
// vector header carries the oracle's value and the testbench refuses a header
// that disagrees with this constant).  Softmax keeps the oracle's order:
// signed maximum (initial INT64_MIN, strict greater-than), fp_safe_exp of the
// wrapping difference, wrapping sum, then p[n] = fp_div(e[n], sum) for every
// key (fault 2 if the lane reports a zero divisor), then att[d] = sum_n
// fp_mul(p[n], v[n][d]) written to arena A at 160 + head*16 + d.  Scores and
// exponentials live in arena S words 0..6, probabilities in 8..14
// (MEMORY.md's S layout).  Every arithmetic step is a lane request: fp_mul,
// fp_safe_exp and fp_div are the F2 blocks, never re-implemented here.
//
// Faults: 3 (shape) when it > 2 before anything is written, 1 on a lane
// internal error, 2 on a zero divisor.  The unit owns arena A's read port,
// one A write port, arena S, the footprint port and the lane while busy.
module bitgpt_attention_unit (
    input  wire          clk,
    input  wire          rst_n,
    input  wire          start,
    output logic         busy,
    output logic         done,
    output logic         fault,
    output logic [3:0]   fault_code,
    input  wire  [1:0]   cfg_it,
    input  wire  [7:0]   cfg_t,
    output logic [3:0]   nk,
    output logic [63:0]  last_att,
    output logic [63:0]  last_max,
    // arena A read (registered, data valid the cycle after the address)
    output logic [8:0]   a_rd_addr,
    input  wire  [63:0]  a_rd_data,
    // arena A write
    output logic         a_wr_en,
    output logic [8:0]   a_wr_addr,
    output logic [63:0]  a_wr_data,
    // arena S read (registered) and write
    output logic [5:0]   s_rd_addr,
    input  wire  [63:0]  s_rd_data,
    output logic         s_wr_en,
    output logic [5:0]   s_wr_addr,
    output logic [63:0]  s_wr_data,
    // footprint memory
    output logic         mem_req_valid,
    input  wire          mem_req_ready,
    output logic         mem_req_write,
    output logic [13:0]  mem_req_address,
    output logic [63:0]  mem_req_write_data,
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
    localparam [13:0] KRING_BASE = 14'd3358;
    localparam [13:0] VRING_BASE = 14'd3934;
    localparam [13:0] KOP_BASE = 14'd4510;
    localparam [13:0] VOP_BASE = 14'd4606;
    localparam [8:0]  Q_BASE = 9'd64;
    localparam [8:0]  K_BASE = 9'd96;
    localparam [8:0]  V_BASE = 9'd128;
    localparam [8:0]  ATT_BASE = 9'd160;
    localparam [5:0]  S_SCORES = 6'd0;
    localparam [5:0]  S_PROBS = 6'd8;
    localparam [63:0] ATTN_SCALE = 64'h0000_4000_0000_0000;   // FP_ONE / 4
    localparam [63:0] INT64_MIN = 64'h8000_0000_0000_0000;
    localparam [2:0]  OP_FP_MUL = 3'd0;
    localparam [2:0]  OP_FP_DIV = 3'd2;
    localparam [2:0]  OP_SAFE_EXP = 3'd4;
    localparam [3:0]  FAULT_LANE = 4'd1;
    localparam [3:0]  FAULT_DIV0 = 4'd2;
    localparam [3:0]  FAULT_SHAPE = 4'd3;

    typedef enum logic [4:0] {
        S_IDLE, S_CHECK,
        S_ST_ADDR, S_ST_DATA, S_ST_WR, S_ST_WR_OP,
        S_HEAD, S_KEY,
        S_DOT_REQ, S_DOT_WAIT, S_DOT_MUL_REQ, S_DOT_MUL_WAIT,
        S_SC_REQ, S_SC_WAIT,
        S_EXP_ADDR, S_EXP_DATA, S_EXP_REQ, S_EXP_WAIT,
        S_P_ADDR, S_P_DATA, S_P_REQ, S_P_WAIT,
        S_PV_D, S_PV_REQ, S_PV_WAIT, S_PV_MUL_REQ, S_PV_MUL_WAIT, S_PV_WRITE,
        S_DONE
    } state_t;
    state_t state;

    logic [1:0]  it;
    logic [7:0]  t;
    logic [2:0]  slot_t;        // t mod 6, the slot of the current token
    logic [2:0]  ring_first;    // slot of the oldest visible ring key
    logic        use_op;        // the OP copy is a visible key (t >= 6)
    logic        storing_v;     // store pass: 0 = k, 1 = v
    logic        hd;            // head
    logic [2:0]  n;             // key index within the visible set
    logic [4:0]  d;             // element index
    logic        key_is_op;     // key n is the OP copy
    logic [2:0]  slot;          // ring slot of key n (when not the OP copy)
    logic [63:0] val;           // k/v element being stored
    logic [63:0] opa, opb;      // lane operands
    logic [63:0] dot, mx, sum, acc;

    function automatic [127:0] sext(input [63:0] x);
        sext = {{64{x[63]}}, x};
    endfunction

    // t mod 6, the visible window and the key count (ORACLE_SEMANTICS.md)
    wire [7:0] t_mod6 = cfg_t % 8'd6;
    wire [2:0] cfg_slot = t_mod6[2:0];
    wire       cfg_full = (cfg_t >= 8'd5);
    wire [2:0] cfg_first = cfg_full ? ((cfg_slot == 3'd5) ? 3'd0 : cfg_slot + 3'd1) : 3'd0;
    wire       cfg_use_op = (cfg_t >= 8'd6);
    wire [3:0] cfg_nk = (cfg_full ? 4'd6 : {1'b0, cfg_t[2:0]} + 4'd1) + {3'd0, cfg_use_op};

    // footprint addressing
    wire [13:0] it_x192 = {5'd0, it, 7'd0} + {6'd0, it, 6'd0};
    wire [13:0] it_x32 = {7'd0, it, 5'd0};
    wire [13:0] slot_x32 = {6'd0, slot, 5'd0};
    wire [13:0] slot_t_x32 = {6'd0, slot_t, 5'd0};
    wire [13:0] d14 = {9'd0, d};
    wire [13:0] key_base = key_is_op ? (KOP_BASE + it_x32) : (KRING_BASE + it_x192 + slot_x32);
    wire [13:0] val_base = key_is_op ? (VOP_BASE + it_x32) : (VRING_BASE + it_x192 + slot_x32);
    wire [13:0] store_ring_addr = (storing_v ? VRING_BASE : KRING_BASE) + it_x192 + slot_t_x32 + d14;
    wire [13:0] store_op_addr = (storing_v ? VOP_BASE : KOP_BASE) + it_x32 + d14;
    wire [8:0]  hd_off = {4'd0, hd, 4'd0};
    wire [8:0]  elem = hd_off + {4'd0, d};
    wire        last_key = ({1'b0, n} + 4'd1 == nk);

    assign busy = (state != S_IDLE);
    assign last_max = mx;

    // ------------------------------------------------------------- muxing
    always_comb begin
        a_rd_addr = 9'd0;
        a_wr_en = 1'b0;
        a_wr_addr = ATT_BASE + elem;
        a_wr_data = acc;
        s_rd_addr = S_SCORES + {3'd0, n};
        s_wr_en = 1'b0;
        s_wr_addr = S_SCORES + {3'd0, n};
        s_wr_data = lane_result[63:0];
        mem_req_valid = 1'b0;
        mem_req_write = 1'b0;
        mem_req_address = 14'd0;
        mem_req_write_data = val;
        lane_req_valid = 1'b0;
        lane_req_op = OP_FP_MUL;
        lane_req_a = sext(opa);
        lane_req_b = sext(opb);
        case (state)
            S_ST_ADDR, S_ST_DATA: a_rd_addr = (storing_v ? V_BASE : K_BASE) + {4'd0, d};
            S_ST_WR: begin
                mem_req_valid = 1'b1;
                mem_req_write = 1'b1;
                mem_req_address = store_ring_addr;
            end
            S_ST_WR_OP: begin
                mem_req_valid = 1'b1;
                mem_req_write = 1'b1;
                mem_req_address = store_op_addr;
            end
            S_DOT_REQ: begin
                a_rd_addr = Q_BASE + elem;
                mem_req_valid = 1'b1;
                mem_req_address = key_base + {5'd0, elem};
            end
            S_DOT_WAIT: a_rd_addr = Q_BASE + elem;
            S_DOT_MUL_REQ, S_PV_MUL_REQ: lane_req_valid = 1'b1;
            S_SC_REQ: begin
                lane_req_valid = 1'b1;
                lane_req_a = sext(dot);
                lane_req_b = sext(ATTN_SCALE);
            end
            S_SC_WAIT, S_EXP_WAIT: s_wr_en = lane_done;
            S_EXP_REQ: begin
                lane_req_valid = 1'b1;
                lane_req_op = OP_SAFE_EXP;
                lane_req_b = 128'd0;
            end
            S_P_REQ: begin
                lane_req_valid = 1'b1;
                lane_req_op = OP_FP_DIV;
                lane_req_b = sext(sum);
            end
            S_P_WAIT: begin
                s_wr_en = lane_done;
                s_wr_addr = S_PROBS + {3'd0, n};
            end
            S_PV_REQ: begin
                s_rd_addr = S_PROBS + {3'd0, n};
                mem_req_valid = 1'b1;
                mem_req_address = val_base + {5'd0, elem};
            end
            S_PV_WAIT: s_rd_addr = S_PROBS + {3'd0, n};
            S_PV_WRITE: a_wr_en = 1'b1;
            default: ;
        endcase
    end

    // ------------------------------------------------------------ control
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= S_IDLE;
            done <= 1'b0;
            fault <= 1'b0;
            fault_code <= 4'd0;
            nk <= 4'd0;
            last_att <= 64'd0;
            it <= 2'd0;
            t <= 8'd0;
            slot_t <= 3'd0;
            ring_first <= 3'd0;
            use_op <= 1'b0;
            storing_v <= 1'b0;
            hd <= 1'b0;
            n <= 3'd0;
            d <= 5'd0;
            key_is_op <= 1'b0;
            slot <= 3'd0;
            val <= 64'd0;
            opa <= 64'd0;
            opb <= 64'd0;
            dot <= 64'd0;
            mx <= 64'd0;
            sum <= 64'd0;
            acc <= 64'd0;
        end else begin
            done <= 1'b0;
            case (state)
                S_IDLE: begin
                    if (start) begin
                        fault <= 1'b0;
                        fault_code <= 4'd0;
                        it <= cfg_it;
                        t <= cfg_t;
                        slot_t <= cfg_slot;
                        ring_first <= cfg_first;
                        use_op <= cfg_use_op;
                        nk <= cfg_nk;
                        storing_v <= 1'b0;
                        d <= 5'd0;
                        state <= S_CHECK;
                    end
                end
                S_CHECK: begin
                    if (it > 2'd2) begin
                        fault <= 1'b1;
                        fault_code <= FAULT_SHAPE;
                        state <= S_DONE;
                    end else begin
                        state <= S_ST_ADDR;
                    end
                end
                // ---- store k then v into the ring slot (and the OP copy at t == 0)
                S_ST_ADDR: state <= S_ST_DATA;
                S_ST_DATA: begin
                    val <= a_rd_data;
                    state <= S_ST_WR;
                end
                S_ST_WR: begin
                    if (mem_req_ready) begin
                        if (t == 8'd0) begin
                            state <= S_ST_WR_OP;
                        end else if (d == 5'd31) begin
                            d <= 5'd0;
                            if (storing_v) begin
                                state <= S_HEAD;
                            end else begin
                                storing_v <= 1'b1;
                                state <= S_ST_ADDR;
                            end
                        end else begin
                            d <= d + 5'd1;
                            state <= S_ST_ADDR;
                        end
                    end
                end
                S_ST_WR_OP: begin
                    if (mem_req_ready) begin
                        if (d == 5'd31) begin
                            d <= 5'd0;
                            if (storing_v) begin
                                state <= S_HEAD;
                            end else begin
                                storing_v <= 1'b1;
                                state <= S_ST_ADDR;
                            end
                        end else begin
                            d <= d + 5'd1;
                            state <= S_ST_ADDR;
                        end
                    end
                end
                // ---- per head: scores over the visible keys
                S_HEAD: begin
                    mx <= INT64_MIN;
                    n <= 3'd0;
                    key_is_op <= use_op;
                    slot <= ring_first;
                    state <= S_KEY;
                end
                S_KEY: begin
                    dot <= 64'd0;
                    d <= 5'd0;
                    state <= S_DOT_REQ;
                end
                S_DOT_REQ: if (mem_req_ready) state <= S_DOT_WAIT;
                S_DOT_WAIT: begin
                    opa <= a_rd_data;
                    if (mem_rsp_valid) begin
                        opb <= mem_rsp_data;
                        state <= S_DOT_MUL_REQ;
                    end
                end
                S_DOT_MUL_REQ: if (lane_req_ready) state <= S_DOT_MUL_WAIT;
                S_DOT_MUL_WAIT: begin
                    if (lane_done) begin
                        if (lane_internal_error) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else begin
                            dot <= dot + lane_result[63:0];
                            if (d == 5'd15) begin
                                state <= S_SC_REQ;
                            end else begin
                                d <= d + 5'd1;
                                state <= S_DOT_REQ;
                            end
                        end
                    end
                end
                S_SC_REQ: if (lane_req_ready) state <= S_SC_WAIT;
                S_SC_WAIT: begin
                    if (lane_done) begin
                        if (lane_internal_error) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else begin
                            if ($signed(lane_result[63:0]) > $signed(mx)) mx <= lane_result[63:0];
                            if (last_key) begin
                                n <= 3'd0;
                                sum <= 64'd0;
                                state <= S_EXP_ADDR;
                            end else begin
                                n <= n + 3'd1;
                                if (key_is_op) begin
                                    key_is_op <= 1'b0;
                                    slot <= ring_first;
                                end else begin
                                    slot <= (slot == 3'd5) ? 3'd0 : slot + 3'd1;
                                end
                                state <= S_KEY;
                            end
                        end
                    end
                end
                // ---- softmax: exponentials of the shifted scores, their sum
                S_EXP_ADDR: state <= S_EXP_DATA;
                S_EXP_DATA: begin
                    opa <= s_rd_data - mx;
                    state <= S_EXP_REQ;
                end
                S_EXP_REQ: if (lane_req_ready) state <= S_EXP_WAIT;
                S_EXP_WAIT: begin
                    if (lane_done) begin
                        if (lane_internal_error) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else begin
                            sum <= sum + lane_result[63:0];
                            if (last_key) begin
                                n <= 3'd0;
                                state <= S_P_ADDR;
                            end else begin
                                n <= n + 3'd1;
                                state <= S_EXP_ADDR;
                            end
                        end
                    end
                end
                // ---- probabilities p[n] = fp_div(e[n], sum)
                S_P_ADDR: state <= S_P_DATA;
                S_P_DATA: begin
                    opa <= s_rd_data;
                    state <= S_P_REQ;
                end
                S_P_REQ: if (lane_req_ready) state <= S_P_WAIT;
                S_P_WAIT: begin
                    if (lane_done) begin
                        if (lane_divide_by_zero) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_DIV0;
                            state <= S_DONE;
                        end else if (lane_internal_error) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else if (last_key) begin
                            d <= 5'd0;
                            state <= S_PV_D;
                        end else begin
                            n <= n + 3'd1;
                            state <= S_P_ADDR;
                        end
                    end
                end
                // ---- weighted values, one output element at a time
                S_PV_D: begin
                    acc <= 64'd0;
                    n <= 3'd0;
                    key_is_op <= use_op;
                    slot <= ring_first;
                    state <= S_PV_REQ;
                end
                S_PV_REQ: if (mem_req_ready) state <= S_PV_WAIT;
                S_PV_WAIT: begin
                    opa <= s_rd_data;
                    if (mem_rsp_valid) begin
                        opb <= mem_rsp_data;
                        state <= S_PV_MUL_REQ;
                    end
                end
                S_PV_MUL_REQ: if (lane_req_ready) state <= S_PV_MUL_WAIT;
                S_PV_MUL_WAIT: begin
                    if (lane_done) begin
                        if (lane_internal_error) begin
                            fault <= 1'b1;
                            fault_code <= FAULT_LANE;
                            state <= S_DONE;
                        end else begin
                            acc <= acc + lane_result[63:0];
                            if (last_key) begin
                                state <= S_PV_WRITE;
                            end else begin
                                n <= n + 3'd1;
                                if (key_is_op) begin
                                    key_is_op <= 1'b0;
                                    slot <= ring_first;
                                end else begin
                                    slot <= (slot == 3'd5) ? 3'd0 : slot + 3'd1;
                                end
                                state <= S_PV_REQ;
                            end
                        end
                    end
                end
                S_PV_WRITE: begin
                    last_att <= acc;
                    if (d == 5'd15) begin
                        if (hd) begin
                            state <= S_DONE;
                        end else begin
                            hd <= 1'b1;
                            state <= S_HEAD;
                        end
                    end else begin
                        d <= d + 5'd1;
                        state <= S_PV_D;
                    end
                end
                S_DONE: begin
                    done <= 1'b1;
                    hd <= 1'b0;
                    state <= S_IDLE;
                end
                default: state <= S_IDLE;
            endcase
        end
    end
endmodule

`default_nettype wire
