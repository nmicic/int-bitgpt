// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The inference engine: arenas, the arithmetic lane, the compute units and the
// command interface that drives them.  F3 brought the LayerNorm and quantizer
// units, a direct lane command and the round/clamp function; F4 added the
// BitLinear matrix-vector unit; F5 adds the attention and embedding units.
// Every unit is reachable through the command port so the same muxing,
// memories and handshakes the sequencer uses are what the vectors exercise.
// The token and run sequencers (bitgpt_sequencer.sv) wrap this core and drive
// the same command port with kinds 8 and 9.
//
// Memories (MEMORY.md, ARCHITECTURE.md):
//   footprint  external 5,120 x 64 (bitgpt_ebr64 on the ECP5), image payload
//              verbatim at word (offset - 448) / 8, K/V state from word 3358;
//   arena A    512 x 64  x@0 h@32 qkv@64 att@160 tmp@192 y@320;
//   arena N    128 x 64  normalized activations xn;
//   arena Q    128 x 8   quantized activations xq;
//   arena S     64 x 64  scores, probabilities, logits.
//
// Command kinds (cmd_kind):
//   1 LANE      cmd_op = lane opcode, arg0/arg1 = a (lo, hi), arg2/arg3 = b;
//               result = the 128-bit lane response, fault 1 on internal error,
//               2 on divide by zero
//   2 ROUND     arg0 = value; result_lo = sign-extended round/clamp code
//   3 LAYERNORM arg0[3:0] n_log2, [12:4] src_base (A), [13] dst_is_n,
//               [22:14] dst_base, [23] affine, [37:24] gain_base,
//               [51:38] bias_base (footprint words)
//   4 QUANTIZE  arg0[3:0] n_log2, arg1 = beta; result_lo = s, result_hi =
//               scale, aux = amax; fault 2 when s == 0
//   5 MATVEC    arg0[3:0] in_log2 (5 or 7), [11:4] outn, [12] bias_en,
//               [13] relu, [14] residual, [15] dst_is_s, [24:16] dst_base,
//               [38:25] w_base, [52:39] bias_base (footprint words); arg1 =
//               scale; xq from arena Q.  result_lo = the last row's y,
//               result_hi = rows written, aux = the last row's int32
//               accumulator sign-extended; fault 3 on shape, 4 on an invalid
//               ternary code (bitgpt_matvec_unit.sv)
//   6 ATTENTION arg0[1:0] it, [15:8] t; q/k/v from arena A 64..159, k and v
//               stored to the footprint rings (and the OP copies at t == 0),
//               att to A 160..191, scores in S 0..6 and probabilities in
//               S 8..14.  result_lo = the last att word, result_hi = the
//               number of visible keys, aux = the last head's maximum score;
//               fault 3 when it > 2, 2 on a zero softmax divisor
//               (bitgpt_attention_unit.sv)
//   7 EMBED     arg0[4:0] tok, [10:8] sig, [18:16] seg; x = tok_emb + sig_emb
//               + seg_emb to arena A 0..31.  result_lo = x[31], result_hi =
//               32; fault 3 on an out-of-range index (bitgpt_embed_unit.sv)
// Fault codes: 1 lane internal error, 2 divide by zero, 3 shape, 4 invalid
// ternary weight code, 5 footprint memory bounds fault, 6 unknown command.
//
// Debug port (simulation and bring-up; the protocol top may tie it off):
// spaces 0 footprint, 1 arena A, 2 arena N, 3 arena Q, 4 arena S.  Served only
// while no command runs.
module bitgpt_engine (
    input  wire          clk,
    input  wire          rst_n,
    // footprint memory
    output logic         mem_req_valid,
    input  wire          mem_req_ready,
    output logic         mem_req_write,
    output logic [13:0]  mem_req_address,
    output logic [63:0]  mem_req_write_data,
    output logic [7:0]   mem_req_write_mask,
    input  wire          mem_rsp_valid,
    output logic         mem_rsp_ready,
    input  wire  [63:0]  mem_rsp_read_data,
    input  wire          mem_fault,
    // commands
    input  wire          cmd_valid,
    output logic         cmd_ready,
    input  wire  [3:0]   cmd_kind,
    input  wire  [2:0]   cmd_op,
    input  wire  [63:0]  cmd_arg0,
    input  wire  [63:0]  cmd_arg1,
    input  wire  [63:0]  cmd_arg2,
    input  wire  [63:0]  cmd_arg3,
    output logic         cmd_done,
    output logic         cmd_fault,
    output logic [3:0]   cmd_fault_code,
    output logic         cmd_degenerate,
    output logic [63:0]  cmd_result_lo,
    output logic [63:0]  cmd_result_hi,
    output logic [63:0]  cmd_aux,
    output logic [63:0]  cmd_cycles,
    output logic         busy,
    // debug access
    input  wire          dbg_valid,
    output logic         dbg_ready,
    input  wire          dbg_write,
    input  wire  [2:0]   dbg_space,
    input  wire  [13:0]  dbg_address,
    input  wire  [63:0]  dbg_wdata,
    output logic         dbg_done,
    output logic [63:0]  dbg_rdata
);
    localparam [3:0] CMD_LANE = 4'd1;
    localparam [3:0] CMD_ROUND = 4'd2;
    localparam [3:0] CMD_LAYERNORM = 4'd3;
    localparam [3:0] CMD_QUANTIZE = 4'd4;
    localparam [3:0] CMD_MATVEC = 4'd5;
    localparam [3:0] CMD_ATTENTION = 4'd6;
    localparam [3:0] CMD_EMBED = 4'd7;
    localparam [3:0] FAULT_LANE = 4'd1;
    localparam [3:0] FAULT_DIV0 = 4'd2;
    localparam [3:0] FAULT_TERNARY = 4'd4;
    localparam [3:0] FAULT_MEMORY = 4'd5;
    localparam [3:0] FAULT_COMMAND = 4'd6;
    localparam [2:0] SPACE_FOOTPRINT = 3'd0;
    localparam [2:0] SPACE_A = 3'd1;
    localparam [2:0] SPACE_N = 3'd2;
    localparam [2:0] SPACE_Q = 3'd3;
    localparam [2:0] SPACE_S = 3'd4;

    typedef enum logic [3:0] {
        E_IDLE, E_LANE_REQ, E_LANE_WAIT, E_ROUND, E_LN_WAIT, E_QUANT_WAIT, E_MATVEC_WAIT,
        E_ATTN_WAIT, E_EMBED_WAIT, E_DONE, E_DBG_WAIT
    } state_t;
    state_t state;

    // ---------------------------------------------------------------- arenas
    logic [8:0]  a_rd_addr;
    logic [63:0] a_rd_data;
    logic        a_wr_en;
    logic [8:0]  a_wr_addr;
    logic [63:0] a_wr_data;
    bitgpt_ebr_bank #(.WIDTH(64), .ADDRESS_BITS(9)) arena_a (
        .clk(clk), .read_enable(1'b1), .read_address(a_rd_addr), .read_data(a_rd_data),
        .write_enable(a_wr_en), .write_address(a_wr_addr), .write_data(a_wr_data));

    logic [6:0]  n_rd_addr;
    logic [63:0] n_rd_data;
    logic        n_wr_en;
    logic [6:0]  n_wr_addr;
    logic [63:0] n_wr_data;
    bitgpt_ebr_bank #(.WIDTH(64), .ADDRESS_BITS(7)) arena_n (
        .clk(clk), .read_enable(1'b1), .read_address(n_rd_addr), .read_data(n_rd_data),
        .write_enable(n_wr_en), .write_address(n_wr_addr), .write_data(n_wr_data));

    logic [6:0]  q_rd_addr;
    logic [7:0]  q_rd_data;
    logic        q_wr_en;
    logic [6:0]  q_wr_addr;
    logic [7:0]  q_wr_data;
    bitgpt_ebr_bank #(.WIDTH(8), .ADDRESS_BITS(7)) arena_q (
        .clk(clk), .read_enable(1'b1), .read_address(q_rd_addr), .read_data(q_rd_data),
        .write_enable(q_wr_en), .write_address(q_wr_addr), .write_data(q_wr_data));

    logic [5:0]  s_rd_addr;
    logic [63:0] s_rd_data;
    logic        s_wr_en;
    logic [5:0]  s_wr_addr;
    logic [63:0] s_wr_data;
    bitgpt_ebr_bank #(.WIDTH(64), .ADDRESS_BITS(6)) arena_s (
        .clk(clk), .read_enable(1'b1), .read_address(s_rd_addr), .read_data(s_rd_data),
        .write_enable(s_wr_en), .write_address(s_wr_addr), .write_data(s_wr_data));

    // ------------------------------------------------------------------ lane
    logic         lane_req_valid;
    logic         lane_req_ready;
    logic [2:0]   lane_req_op;
    logic [127:0] lane_req_a;
    logic [127:0] lane_req_b;
    logic         lane_busy;
    logic         lane_done;
    logic [127:0] lane_result;
    logic         lane_divide_by_zero;
    logic         lane_internal_error;
    logic         lane_port_ready;
    bitgpt_lane_port lane (
        .clk(clk), .rst_n(rst_n),
        .req_valid(lane_req_valid), .req_ready(lane_port_ready), .req_op(lane_req_op),
        .req_a(lane_req_a), .req_b(lane_req_b),
        .busy(lane_busy), .done(lane_done), .result(lane_result),
        .divide_by_zero(lane_divide_by_zero), .internal_error(lane_internal_error));

    // The units' request mux is registered before the lane.  The units'
    // state, the four-way operand mux and the lane's request-cycle logic
    // would otherwise be one combinational path across the die (the first F5
    // route missed 50 MHz on exactly that path).  A unit sees its request
    // accepted when the register takes it; the lane takes it on the next
    // cycle it is ready.  Every unit waits for the lane's done pulse before
    // its next request, so the one-deep register never holds more than the
    // request in flight and the response order is unchanged.
    logic         lane_mux_valid;
    logic [2:0]   lane_mux_op;
    logic [127:0] lane_mux_a;
    logic [127:0] lane_mux_b;
    assign lane_req_ready = !lane_req_valid || lane_port_ready;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            lane_req_valid <= 1'b0;
            lane_req_op <= 3'd0;
            lane_req_a <= 128'd0;
            lane_req_b <= 128'd0;
        end else if (lane_req_ready) begin
            lane_req_valid <= lane_mux_valid;
            lane_req_op <= lane_mux_op;
            lane_req_a <= lane_mux_a;
            lane_req_b <= lane_mux_b;
        end
    end

    // ----------------------------------------------------------- LayerNorm
    logic         ln_start, ln_busy, ln_done, ln_fault, ln_degenerate;
    logic [3:0]   ln_fault_code;
    logic [8:0]   ln_a_rd_addr;
    logic         ln_wr_en;
    logic [8:0]   ln_wr_addr;
    logic [63:0]  ln_wr_data;
    logic         ln_mem_req_valid;
    logic [13:0]  ln_mem_req_address;
    logic         ln_lane_req_valid;
    logic [2:0]   ln_lane_req_op;
    logic [127:0] ln_lane_req_a, ln_lane_req_b;
    // latched command arguments
    logic [63:0]  arg0, arg1, arg2, arg3;
    logic [2:0]   op;
    bitgpt_layernorm_unit layernorm (
        .clk(clk), .rst_n(rst_n), .start(ln_start), .busy(ln_busy), .done(ln_done),
        .fault(ln_fault), .fault_code(ln_fault_code), .degenerate(ln_degenerate),
        .cfg_n_log2(arg0[3:0]), .cfg_src_base(arg0[12:4]), .cfg_dst_is_n(arg0[13]),
        .cfg_dst_base(arg0[22:14]), .cfg_affine(arg0[23]), .cfg_gain_base(arg0[37:24]),
        .cfg_bias_base(arg0[51:38]),
        .a_rd_addr(ln_a_rd_addr), .a_rd_data(a_rd_data),
        .wr_en(ln_wr_en), .wr_addr(ln_wr_addr), .wr_data(ln_wr_data),
        .mem_req_valid(ln_mem_req_valid), .mem_req_ready(mem_req_ready),
        .mem_req_address(ln_mem_req_address), .mem_rsp_valid(mem_rsp_valid),
        .mem_rsp_data(mem_rsp_read_data),
        .lane_req_valid(ln_lane_req_valid), .lane_req_ready(lane_req_ready),
        .lane_req_op(ln_lane_req_op), .lane_req_a(ln_lane_req_a), .lane_req_b(ln_lane_req_b),
        .lane_done(lane_done), .lane_result(lane_result),
        .lane_divide_by_zero(lane_divide_by_zero), .lane_internal_error(lane_internal_error));

    // ----------------------------------------------------------- quantizer
    logic         qz_start, qz_busy, qz_done, qz_fault;
    logic [3:0]   qz_fault_code;
    logic [63:0]  qz_amax, qz_s, qz_scale;
    logic [6:0]   qz_n_rd_addr;
    logic         qz_q_wr_en;
    logic [6:0]   qz_q_wr_addr;
    logic [7:0]   qz_q_wr_data;
    logic         qz_lane_req_valid;
    logic [2:0]   qz_lane_req_op;
    logic [127:0] qz_lane_req_a, qz_lane_req_b;
    bitgpt_quantizer_unit quantizer (
        .clk(clk), .rst_n(rst_n), .start(qz_start), .busy(qz_busy), .done(qz_done),
        .fault(qz_fault), .fault_code(qz_fault_code),
        .cfg_n_log2(arg0[3:0]), .cfg_beta(arg1),
        .amax(qz_amax), .s(qz_s), .scale(qz_scale),
        .n_rd_addr(qz_n_rd_addr), .n_rd_data(n_rd_data),
        .q_wr_en(qz_q_wr_en), .q_wr_addr(qz_q_wr_addr), .q_wr_data(qz_q_wr_data),
        .lane_req_valid(qz_lane_req_valid), .lane_req_ready(lane_req_ready),
        .lane_req_op(qz_lane_req_op), .lane_req_a(qz_lane_req_a), .lane_req_b(qz_lane_req_b),
        .lane_done(lane_done), .lane_result(lane_result),
        .lane_divide_by_zero(lane_divide_by_zero), .lane_internal_error(lane_internal_error));

    // -------------------------------------------------------------- matvec
    logic         mv_start, mv_busy, mv_done, mv_fault;
    logic [3:0]   mv_fault_code;
    logic [63:0]  mv_last_y;
    logic [31:0]  mv_last_acc;
    logic [7:0]   mv_rows_done;
    logic [6:0]   mv_q_rd_addr;
    logic [8:0]   mv_a_rd_addr;
    logic         mv_wr_en;
    logic [8:0]   mv_wr_addr;
    logic [63:0]  mv_wr_data;
    logic         mv_mem_req_valid;
    logic [13:0]  mv_mem_req_address;
    bitgpt_matvec_unit matvec (
        .clk(clk), .rst_n(rst_n), .start(mv_start), .busy(mv_busy), .done(mv_done),
        .fault(mv_fault), .fault_code(mv_fault_code),
        .cfg_in_log2(arg0[3:0]), .cfg_outn(arg0[11:4]), .cfg_bias_en(arg0[12]),
        .cfg_relu(arg0[13]), .cfg_residual(arg0[14]), .cfg_dst_is_s(arg0[15]),
        .cfg_dst_base(arg0[24:16]), .cfg_w_base(arg0[38:25]), .cfg_bias_base(arg0[52:39]),
        .cfg_scale(arg1),
        .last_y(mv_last_y), .last_acc(mv_last_acc), .rows_done(mv_rows_done),
        .q_rd_addr(mv_q_rd_addr), .q_rd_data(q_rd_data),
        .a_rd_addr(mv_a_rd_addr), .a_rd_data(a_rd_data),
        .wr_en(mv_wr_en), .wr_addr(mv_wr_addr), .wr_data(mv_wr_data),
        .mem_req_valid(mv_mem_req_valid), .mem_req_ready(mem_req_ready),
        .mem_req_address(mv_mem_req_address), .mem_rsp_valid(mem_rsp_valid),
        .mem_rsp_data(mem_rsp_read_data));

    // ----------------------------------------------------------- attention
    logic         at_start, at_busy, at_done, at_fault;
    logic [3:0]   at_fault_code;
    logic [3:0]   at_nk;
    logic [63:0]  at_last_att, at_last_max;
    logic [8:0]   at_a_rd_addr;
    logic         at_a_wr_en;
    logic [8:0]   at_a_wr_addr;
    logic [63:0]  at_a_wr_data;
    logic [5:0]   at_s_rd_addr;
    logic         at_s_wr_en;
    logic [5:0]   at_s_wr_addr;
    logic [63:0]  at_s_wr_data;
    logic         at_mem_req_valid;
    logic         at_mem_req_write;
    logic [13:0]  at_mem_req_address;
    logic [63:0]  at_mem_req_write_data;
    logic         at_lane_req_valid;
    logic [2:0]   at_lane_req_op;
    logic [127:0] at_lane_req_a, at_lane_req_b;
    bitgpt_attention_unit attention (
        .clk(clk), .rst_n(rst_n), .start(at_start), .busy(at_busy), .done(at_done),
        .fault(at_fault), .fault_code(at_fault_code),
        .cfg_it(arg0[1:0]), .cfg_t(arg0[15:8]),
        .nk(at_nk), .last_att(at_last_att), .last_max(at_last_max),
        .a_rd_addr(at_a_rd_addr), .a_rd_data(a_rd_data),
        .a_wr_en(at_a_wr_en), .a_wr_addr(at_a_wr_addr), .a_wr_data(at_a_wr_data),
        .s_rd_addr(at_s_rd_addr), .s_rd_data(s_rd_data),
        .s_wr_en(at_s_wr_en), .s_wr_addr(at_s_wr_addr), .s_wr_data(at_s_wr_data),
        .mem_req_valid(at_mem_req_valid), .mem_req_ready(mem_req_ready),
        .mem_req_write(at_mem_req_write), .mem_req_address(at_mem_req_address),
        .mem_req_write_data(at_mem_req_write_data),
        .mem_rsp_valid(mem_rsp_valid), .mem_rsp_data(mem_rsp_read_data),
        .lane_req_valid(at_lane_req_valid), .lane_req_ready(lane_req_ready),
        .lane_req_op(at_lane_req_op), .lane_req_a(at_lane_req_a), .lane_req_b(at_lane_req_b),
        .lane_done(lane_done), .lane_result(lane_result),
        .lane_divide_by_zero(lane_divide_by_zero), .lane_internal_error(lane_internal_error));

    // ----------------------------------------------------------- embedding
    logic         em_start, em_busy, em_done, em_fault;
    logic [3:0]   em_fault_code;
    logic [63:0]  em_last_x;
    logic         em_a_wr_en;
    logic [8:0]   em_a_wr_addr;
    logic [63:0]  em_a_wr_data;
    logic         em_mem_req_valid;
    logic [13:0]  em_mem_req_address;
    bitgpt_embed_unit embed (
        .clk(clk), .rst_n(rst_n), .start(em_start), .busy(em_busy), .done(em_done),
        .fault(em_fault), .fault_code(em_fault_code),
        .cfg_tok(arg0[4:0]), .cfg_sig(arg0[10:8]), .cfg_seg(arg0[18:16]),
        .last_x(em_last_x),
        .a_wr_en(em_a_wr_en), .a_wr_addr(em_a_wr_addr), .a_wr_data(em_a_wr_data),
        .mem_req_valid(em_mem_req_valid), .mem_req_ready(mem_req_ready),
        .mem_req_address(em_mem_req_address), .mem_rsp_valid(mem_rsp_valid),
        .mem_rsp_data(mem_rsp_read_data));

    // --------------------------------------------------------- round/clamp
    logic signed [7:0] round_code;
    logic              round_valid;
    bitgpt_round_clamp rounder (
        .clk(clk), .rst_n(rst_n),
        .in_valid((state == E_IDLE) && cmd_valid && (cmd_kind == CMD_ROUND)),
        .value(cmd_arg0), .out_valid(round_valid), .code(round_code));

    // ------------------------------------------------------- debug latches
    logic        dbg_write_q;
    logic [2:0]  dbg_space_q;
    logic        dbg_accept;
    logic        dbg_mem_access;
    logic        mem_fault_seen;
    logic        eng_lane_req_valid;

    assign busy = (state != E_IDLE);
    assign cmd_ready = (state == E_IDLE);
    assign dbg_accept = (state == E_IDLE) && !cmd_valid && dbg_valid &&
                        (dbg_space != SPACE_FOOTPRINT || mem_req_ready);
    assign dbg_ready = dbg_accept;
    assign dbg_mem_access = dbg_accept && (dbg_space == SPACE_FOOTPRINT);
    assign eng_lane_req_valid = (state == E_LANE_REQ);
    assign mem_rsp_ready = 1'b1;

    // ------------------------------------------------------------- muxing
    always_comb begin
        // arena A
        a_rd_addr = ln_busy ? ln_a_rd_addr : mv_busy ? mv_a_rd_addr :
                    at_busy ? at_a_rd_addr : dbg_address[8:0];
        a_wr_en = ln_busy ? (ln_wr_en && !arg0[13]) :
                  mv_busy ? (mv_wr_en && !arg0[15]) :
                  at_busy ? at_a_wr_en :
                  em_busy ? em_a_wr_en :
                  (dbg_accept && dbg_write && dbg_space == SPACE_A);
        a_wr_addr = ln_busy ? ln_wr_addr : mv_busy ? mv_wr_addr :
                    at_busy ? at_a_wr_addr : em_busy ? em_a_wr_addr : dbg_address[8:0];
        a_wr_data = ln_busy ? ln_wr_data : mv_busy ? mv_wr_data :
                    at_busy ? at_a_wr_data : em_busy ? em_a_wr_data : dbg_wdata;
        // arena N
        n_rd_addr = qz_busy ? qz_n_rd_addr : dbg_address[6:0];
        n_wr_en = ln_busy ? (ln_wr_en && arg0[13]) : (dbg_accept && dbg_write && dbg_space == SPACE_N);
        n_wr_addr = ln_busy ? ln_wr_addr[6:0] : dbg_address[6:0];
        n_wr_data = ln_busy ? ln_wr_data : dbg_wdata;
        // arena Q
        q_rd_addr = mv_busy ? mv_q_rd_addr : dbg_address[6:0];
        q_wr_en = qz_busy ? qz_q_wr_en : (dbg_accept && dbg_write && dbg_space == SPACE_Q);
        q_wr_addr = qz_busy ? qz_q_wr_addr : dbg_address[6:0];
        q_wr_data = qz_busy ? qz_q_wr_data : dbg_wdata[7:0];
        // arena S
        s_rd_addr = at_busy ? at_s_rd_addr : dbg_address[5:0];
        s_wr_en = mv_busy ? (mv_wr_en && arg0[15]) :
                  at_busy ? at_s_wr_en :
                  (dbg_accept && dbg_write && dbg_space == SPACE_S);
        s_wr_addr = mv_busy ? mv_wr_addr[5:0] : at_busy ? at_s_wr_addr : dbg_address[5:0];
        s_wr_data = mv_busy ? mv_wr_data : at_busy ? at_s_wr_data : dbg_wdata;
        // footprint memory: the attention unit's ring stores are the only
        // writes outside the debug port
        mem_req_valid = ln_busy ? ln_mem_req_valid : mv_busy ? mv_mem_req_valid :
                        at_busy ? at_mem_req_valid : em_busy ? em_mem_req_valid : dbg_mem_access;
        mem_req_write = at_busy ? at_mem_req_write :
                        (ln_busy || mv_busy || em_busy) ? 1'b0 : dbg_write;
        mem_req_address = ln_busy ? ln_mem_req_address : mv_busy ? mv_mem_req_address :
                          at_busy ? at_mem_req_address : em_busy ? em_mem_req_address : dbg_address;
        mem_req_write_data = at_busy ? at_mem_req_write_data : dbg_wdata;
        mem_req_write_mask = 8'hFF;
        // lane (into the request register above)
        if (ln_busy) begin
            lane_mux_valid = ln_lane_req_valid;
            lane_mux_op = ln_lane_req_op;
            lane_mux_a = ln_lane_req_a;
            lane_mux_b = ln_lane_req_b;
        end else if (qz_busy) begin
            lane_mux_valid = qz_lane_req_valid;
            lane_mux_op = qz_lane_req_op;
            lane_mux_a = qz_lane_req_a;
            lane_mux_b = qz_lane_req_b;
        end else if (at_busy) begin
            lane_mux_valid = at_lane_req_valid;
            lane_mux_op = at_lane_req_op;
            lane_mux_a = at_lane_req_a;
            lane_mux_b = at_lane_req_b;
        end else begin
            lane_mux_valid = eng_lane_req_valid;
            lane_mux_op = op;
            lane_mux_a = {arg1, arg0};
            lane_mux_b = {arg3, arg2};
        end
    end

    // ------------------------------------------------------------ control
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state <= E_IDLE;
            cmd_done <= 1'b0;
            cmd_fault <= 1'b0;
            cmd_fault_code <= 4'd0;
            cmd_degenerate <= 1'b0;
            cmd_result_lo <= 64'd0;
            cmd_result_hi <= 64'd0;
            cmd_aux <= 64'd0;
            cmd_cycles <= 64'd0;
            arg0 <= 64'd0;
            arg1 <= 64'd0;
            arg2 <= 64'd0;
            arg3 <= 64'd0;
            op <= 3'd0;
            ln_start <= 1'b0;
            qz_start <= 1'b0;
            mv_start <= 1'b0;
            at_start <= 1'b0;
            em_start <= 1'b0;
            dbg_done <= 1'b0;
            dbg_rdata <= 64'd0;
            dbg_write_q <= 1'b0;
            dbg_space_q <= 3'd0;
            mem_fault_seen <= 1'b0;
        end else begin
            cmd_done <= 1'b0;
            dbg_done <= 1'b0;
            ln_start <= 1'b0;
            qz_start <= 1'b0;
            mv_start <= 1'b0;
            at_start <= 1'b0;
            em_start <= 1'b0;
            if (state != E_IDLE && state != E_DBG_WAIT) cmd_cycles <= cmd_cycles + 64'd1;
            if (mem_fault) mem_fault_seen <= 1'b1;
            case (state)
                E_IDLE: begin
                    if (cmd_valid) begin
                        arg0 <= cmd_arg0;
                        arg1 <= cmd_arg1;
                        arg2 <= cmd_arg2;
                        arg3 <= cmd_arg3;
                        op <= cmd_op;
                        cmd_fault <= 1'b0;
                        cmd_fault_code <= 4'd0;
                        cmd_degenerate <= 1'b0;
                        cmd_cycles <= 64'd0;
                        mem_fault_seen <= 1'b0;
                        case (cmd_kind)
                            CMD_LANE: state <= E_LANE_REQ;
                            CMD_ROUND: state <= E_ROUND;
                            CMD_LAYERNORM: begin ln_start <= 1'b1; state <= E_LN_WAIT; end
                            CMD_QUANTIZE: begin qz_start <= 1'b1; state <= E_QUANT_WAIT; end
                            CMD_MATVEC: begin mv_start <= 1'b1; state <= E_MATVEC_WAIT; end
                            CMD_ATTENTION: begin at_start <= 1'b1; state <= E_ATTN_WAIT; end
                            CMD_EMBED: begin em_start <= 1'b1; state <= E_EMBED_WAIT; end
                            default: begin
                                cmd_fault <= 1'b1;
                                cmd_fault_code <= FAULT_COMMAND;
                                state <= E_DONE;
                            end
                        endcase
                    end else if (dbg_accept) begin
                        dbg_write_q <= dbg_write;
                        dbg_space_q <= dbg_space;
                        state <= E_DBG_WAIT;
                    end
                end
                E_LANE_REQ: if (lane_req_ready) state <= E_LANE_WAIT;
                E_LANE_WAIT: begin
                    if (lane_done) begin
                        cmd_result_lo <= lane_result[63:0];
                        cmd_result_hi <= lane_result[127:64];
                        if (lane_divide_by_zero) begin
                            cmd_fault <= 1'b1;
                            cmd_fault_code <= FAULT_DIV0;
                        end else if (lane_internal_error) begin
                            cmd_fault <= 1'b1;
                            cmd_fault_code <= FAULT_LANE;
                        end
                        state <= E_DONE;
                    end
                end
                E_ROUND: begin
                    if (round_valid) begin
                        cmd_result_lo <= {{56{round_code[7]}}, round_code};
                        cmd_result_hi <= 64'd0;
                        state <= E_DONE;
                    end
                end
                E_LN_WAIT: begin
                    if (ln_done) begin
                        cmd_fault <= ln_fault;
                        cmd_fault_code <= ln_fault_code;
                        cmd_degenerate <= ln_degenerate;
                        state <= E_DONE;
                    end
                end
                E_QUANT_WAIT: begin
                    if (qz_done) begin
                        cmd_fault <= qz_fault;
                        cmd_fault_code <= qz_fault_code;
                        cmd_result_lo <= qz_s;
                        cmd_result_hi <= qz_scale;
                        cmd_aux <= qz_amax;
                        state <= E_DONE;
                    end
                end
                E_MATVEC_WAIT: begin
                    if (mv_done) begin
                        cmd_fault <= mv_fault;
                        cmd_fault_code <= mv_fault_code;
                        cmd_result_lo <= mv_last_y;
                        cmd_result_hi <= {56'd0, mv_rows_done};
                        cmd_aux <= {{32{mv_last_acc[31]}}, mv_last_acc};
                        state <= E_DONE;
                    end
                end
                E_ATTN_WAIT: begin
                    if (at_done) begin
                        cmd_fault <= at_fault;
                        cmd_fault_code <= at_fault_code;
                        cmd_result_lo <= at_last_att;
                        cmd_result_hi <= {60'd0, at_nk};
                        cmd_aux <= at_last_max;
                        state <= E_DONE;
                    end
                end
                E_EMBED_WAIT: begin
                    if (em_done) begin
                        cmd_fault <= em_fault;
                        cmd_fault_code <= em_fault_code;
                        cmd_result_lo <= em_last_x;
                        cmd_result_hi <= 64'd32;
                        cmd_aux <= 64'd0;
                        state <= E_DONE;
                    end
                end
                E_DONE: begin
                    if (mem_fault_seen && !cmd_fault) begin
                        cmd_fault <= 1'b1;
                        cmd_fault_code <= FAULT_MEMORY;
                    end
                    cmd_done <= 1'b1;
                    state <= E_IDLE;
                end
                E_DBG_WAIT: begin
                    if (dbg_write_q) begin
                        dbg_done <= 1'b1;
                        state <= E_IDLE;
                    end else if (dbg_space_q == SPACE_FOOTPRINT) begin
                        if (mem_rsp_valid) begin
                            dbg_rdata <= mem_rsp_read_data;
                            dbg_done <= 1'b1;
                            state <= E_IDLE;
                        end
                    end else begin
                        case (dbg_space_q)
                            SPACE_A: dbg_rdata <= a_rd_data;
                            SPACE_N: dbg_rdata <= n_rd_data;
                            SPACE_Q: dbg_rdata <= {56'd0, q_rd_data};
                            default: dbg_rdata <= s_rd_data;
                        endcase
                        dbg_done <= 1'b1;
                        state <= E_IDLE;
                    end
                end
                default: state <= E_IDLE;
            endcase
        end
    end
endmodule

`default_nettype wire
