// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The token and run sequencers: bitgpt_model.h's forward_token and run_op as
// microprograms of the engine's own commands, behind two more command kinds on
// the engine's port list.  Kinds 1..7 (and unknown kinds) pass straight through
// to the core, so every F3/F4/F5 unit vector still drives the same core; the
// sequencer only takes the port while it runs.
//
//   8 TOKEN  arg0[4:0] tok, [10:8] sig, [18:16] seg, [31:24] t.  One token
//            through the network: EMBED; three iterations of LN1 (affine) ->
//            BitLinear QKV -> ATTENTION -> BitLinear PROJ (+x) -> LN2 (affine)
//            -> BitLinear FC1 (ReLU) -> BitLinear FC2 (+x); final LN (affine)
//            -> BitLinear HEAD into arena S 16..32.  Every BitLinear is the
//            oracle's: LAYERNORM (plain, into arena N), the tensor's beta read
//            from footprint word 3345 + 3*kind + layer, QUANTIZE, MATVEC with
//            the quantizer's scale.  result_lo = logits[1], result_hi =
//            logits[2], aux = the fold below over this token's 17 logits;
//            cmd_degenerate = any LayerNorm of the token reported degenerate.
//   9 RUN    arg0 = a, arg1 = b, arg2[4:0] = op_tok, arg2[14:8] = n (1..64).
//            run_op: TOKEN(op_tok, 4, 0, 0); per bit i: TOKEN(1 + a_i, i mod 4,
//            1, 3i+1), TOKEN(1 + b_i, i mod 4, 2, 3i+2), bit = logits[2] >
//            logits[1] (signed), TOKEN(1 + bit, i mod 4, 4, 3i+3).  result_lo
//            = r (bit i at position i), result_hi = tokens completed (3n+1),
//            aux = the fold continued over every logit of every token.
//            Fault 3 (shape) when n is 0 or above 64, before any token.
//
// The fold is chk = rotl(chk, 1) ^ logit over the 17 logits in index order,
// starting from 0 at command acceptance, so a RUN's aux is a full-forward
// digest: the head after every token, not only after B tokens
// (ORACLE_SEMANTICS.md, "The F5 barrier manifest").  The K/V rings are never
// cleared, as in the C model.  A sub-command fault ends the command with that
// fault code; result_hi then counts the tokens that completed.  The external
// debug port is served only while the sequencer is idle.
module bitgpt_sequencer (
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
    // Tokens completed so far by the command in flight.  PROTOCOL.md:314 and
    // :412-413 publish this as the token index of a BUSY reply and of a
    // STATUS_REP whose outcome is PENDING.  It is cleared when a command is
    // accepted, incremented at W_TOKEN_END, and holds the finished command's
    // final count from cmd_done until the next accept -- so a consumer must
    // qualify it with its own in-flight flag rather than trusting it alone.
    output wire  [31:0]  run_token,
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
    localparam [3:0] CMD_LAYERNORM = 4'd3;
    localparam [3:0] CMD_QUANTIZE = 4'd4;
    localparam [3:0] CMD_MATVEC = 4'd5;
    localparam [3:0] CMD_ATTENTION = 4'd6;
    localparam [3:0] CMD_EMBED = 4'd7;
    localparam [3:0] CMD_TOKEN = 4'd8;
    localparam [3:0] CMD_RUN = 4'd9;
    localparam [3:0] FAULT_SHAPE = 4'd3;
    localparam [2:0] SPACE_FOOTPRINT = 3'd0;
    localparam [2:0] SPACE_S = 3'd4;
    // footprint words (MEMORY.md)
    localparam [13:0] QKV_W = 14'd0;
    localparam [13:0] PROJ_W = 14'd288;
    localparam [13:0] FC1_W = 14'd384;
    localparam [13:0] FC2_W = 14'd768;
    localparam [13:0] HEAD_W = 14'd1152;
    localparam [13:0] LNF_W = 14'd2033;
    localparam [13:0] LNF_B = 14'd2065;
    localparam [13:0] LN1_W = 14'd2097;
    localparam [13:0] LN1_B = 14'd2193;
    localparam [13:0] LN2_W = 14'd2289;
    localparam [13:0] LN2_B = 14'd2385;
    localparam [13:0] QKV_B = 14'd2481;
    localparam [13:0] PROJ_B = 14'd2769;
    localparam [13:0] FC1_B = 14'd2865;
    localparam [13:0] FC2_B = 14'd3249;
    localparam [13:0] BETAS = 14'd3345;
    // arenas
    localparam [8:0] A_X = 9'd0;
    localparam [8:0] A_H = 9'd32;
    localparam [8:0] A_QKV = 9'd64;
    localparam [8:0] A_ATT = 9'd160;
    localparam [8:0] A_TMP = 9'd192;
    localparam [13:0] S_LOGITS = 14'd16;
    // token stream constants (bitgpt_model.h)
    localparam [4:0] BIT0 = 5'd1;
    localparam [2:0] SIG_NONE = 3'd4;
    localparam [2:0] SEG_OP = 3'd0;
    localparam [2:0] SEG_A = 3'd1;
    localparam [2:0] SEG_B = 3'd2;
    localparam [2:0] SEG_R = 3'd4;

    // the token microprogram
    localparam [4:0] ST_EMBED = 5'd0, ST_LN1 = 5'd1, ST_LN1N = 5'd2, ST_BETA_QKV = 5'd3,
                     ST_QZ_QKV = 5'd4, ST_MV_QKV = 5'd5, ST_ATTN = 5'd6, ST_LNPN = 5'd7,
                     ST_BETA_PROJ = 5'd8, ST_QZ_PROJ = 5'd9, ST_MV_PROJ = 5'd10, ST_LN2 = 5'd11,
                     ST_LN2N = 5'd12, ST_BETA_FC1 = 5'd13, ST_QZ_FC1 = 5'd14, ST_MV_FC1 = 5'd15,
                     ST_LNTN = 5'd16, ST_BETA_FC2 = 5'd17, ST_QZ_FC2 = 5'd18, ST_MV_FC2 = 5'd19,
                     ST_LNF = 5'd20, ST_LNFN = 5'd21, ST_BETA_HEAD = 5'd22, ST_QZ_HEAD = 5'd23,
                     ST_MV_HEAD = 5'd24, ST_LOGITS = 5'd25;

    typedef enum logic [3:0] {
        W_IDLE, W_TOKEN_START, W_STEP, W_CMD_ISSUE, W_CMD_WAIT, W_DBG_ISSUE, W_DBG_WAIT,
        W_ADVANCE, W_TOKEN_END, W_DONE
    } wstate_t;
    wstate_t wstate;

    // ------------------------------------------------------------- the core
    logic         eng_cmd_valid, eng_cmd_ready, eng_cmd_done, eng_cmd_fault, eng_cmd_degenerate, eng_busy;
    logic [3:0]   eng_cmd_kind, eng_cmd_fault_code;
    logic [2:0]   eng_cmd_op;
    logic [63:0]  eng_cmd_arg0, eng_cmd_arg1, eng_cmd_arg2, eng_cmd_arg3;
    logic [63:0]  eng_cmd_result_lo, eng_cmd_result_hi, eng_cmd_aux, eng_cmd_cycles;
    logic         eng_dbg_valid, eng_dbg_ready, eng_dbg_write, eng_dbg_done;
    logic [2:0]   eng_dbg_space;
    logic [13:0]  eng_dbg_address;
    logic [63:0]  eng_dbg_wdata, eng_dbg_rdata;

    bitgpt_engine core (
        .clk(clk), .rst_n(rst_n),
        .mem_req_valid(mem_req_valid), .mem_req_ready(mem_req_ready), .mem_req_write(mem_req_write),
        .mem_req_address(mem_req_address), .mem_req_write_data(mem_req_write_data),
        .mem_req_write_mask(mem_req_write_mask), .mem_rsp_valid(mem_rsp_valid),
        .mem_rsp_ready(mem_rsp_ready), .mem_rsp_read_data(mem_rsp_read_data), .mem_fault(mem_fault),
        .cmd_valid(eng_cmd_valid), .cmd_ready(eng_cmd_ready), .cmd_kind(eng_cmd_kind), .cmd_op(eng_cmd_op),
        .cmd_arg0(eng_cmd_arg0), .cmd_arg1(eng_cmd_arg1), .cmd_arg2(eng_cmd_arg2), .cmd_arg3(eng_cmd_arg3),
        .cmd_done(eng_cmd_done), .cmd_fault(eng_cmd_fault), .cmd_fault_code(eng_cmd_fault_code),
        .cmd_degenerate(eng_cmd_degenerate), .cmd_result_lo(eng_cmd_result_lo),
        .cmd_result_hi(eng_cmd_result_hi), .cmd_aux(eng_cmd_aux), .cmd_cycles(eng_cmd_cycles),
        .busy(eng_busy),
        .dbg_valid(eng_dbg_valid), .dbg_ready(eng_dbg_ready), .dbg_write(eng_dbg_write),
        .dbg_space(eng_dbg_space), .dbg_address(eng_dbg_address), .dbg_wdata(eng_dbg_wdata),
        .dbg_done(eng_dbg_done), .dbg_rdata(eng_dbg_rdata));

    // ------------------------------------------------------------ registers
    logic        seq_owns;          // the last accepted host command was TOKEN or RUN
    logic        seq_done, seq_fault, seq_degenerate;
    logic [3:0]  seq_fault_code;
    logic [63:0] seq_result_lo, seq_result_hi, seq_aux, seq_cycles;
    logic        is_run;
    logic [4:0]  step;
    logic [1:0]  it;
    logic [4:0]  k;                 // logit index
    logic [4:0]  tok;
    logic [2:0]  sig, seg;
    logic [7:0]  t;
    logic [63:0] beta, scale, logit1, logit2, chk;
    logic [63:0] a, b, r;
    logic [4:0]  op_tok;
    logic [6:0]  n;
    logic [5:0]  i;
    logic [1:0]  phase;             // 0 OP, 1 A, 2 B, 3 R
    logic        rbit;
    logic [7:0]  tokens;
    assign run_token = {24'd0, tokens};

    wire seq_busy = (wstate != W_IDLE);
    wire is_seq_kind = (cmd_kind == CMD_TOKEN) || (cmd_kind == CMD_RUN);
    wire accept = (wstate == W_IDLE) && cmd_valid && eng_cmd_ready;

    // ------------------------------------------------- sub-command encoding
    function automatic [63:0] ln_args(input [3:0] n_log2, input [8:0] src, input dst_is_n,
                                      input [8:0] dst, input affine, input [13:0] gain,
                                      input [13:0] bias);
        ln_args = {12'd0, bias, gain, affine, dst, dst_is_n, src, n_log2};
    endfunction

    function automatic [63:0] mv_args(input [3:0] in_log2, input [7:0] outn, input bias_en,
                                      input relu, input residual, input dst_is_s, input [8:0] dst,
                                      input [13:0] w_base, input [13:0] bias_base);
        mv_args = {11'd0, bias_base, w_base, dst, dst_is_s, residual, relu, bias_en, outn, in_log2};
    endfunction

    wire [13:0] l32 = {7'd0, it, 5'd0};
    wire [13:0] l96 = {6'd0, it, 6'd0} + {7'd0, it, 5'd0};
    wire [13:0] l128 = {5'd0, it, 7'd0};
    wire [13:0] l_it = {12'd0, it};

    logic        sub_is_dbg;
    logic [2:0]  sub_dbg_space;
    logic [13:0] sub_dbg_address;
    logic [3:0]  sub_kind;
    logic [63:0] sub_arg0, sub_arg1;
    always_comb begin
        sub_is_dbg = 1'b0;
        sub_dbg_space = SPACE_FOOTPRINT;
        sub_dbg_address = 14'd0;
        sub_kind = CMD_EMBED;
        sub_arg0 = 64'd0;
        sub_arg1 = 64'd0;
        case (step)
            ST_EMBED: begin
                sub_kind = CMD_EMBED;
                sub_arg0 = {45'd0, seg, 5'd0, sig, 3'd0, tok};
            end
            ST_LN1: begin
                sub_kind = CMD_LAYERNORM;
                sub_arg0 = ln_args(4'd5, A_X, 1'b0, A_H, 1'b1, LN1_W + l32, LN1_B + l32);
            end
            ST_LN1N, ST_LN2N, ST_LNFN: begin
                sub_kind = CMD_LAYERNORM;
                sub_arg0 = ln_args(4'd5, A_H, 1'b1, 9'd0, 1'b0, 14'd0, 14'd0);
            end
            ST_BETA_QKV: begin sub_is_dbg = 1'b1; sub_dbg_address = BETAS + l_it; end
            ST_QZ_QKV, ST_QZ_PROJ, ST_QZ_FC1, ST_QZ_HEAD: begin
                sub_kind = CMD_QUANTIZE;
                sub_arg0 = 64'd5;
                sub_arg1 = beta;
            end
            ST_MV_QKV: begin
                sub_kind = CMD_MATVEC;
                sub_arg0 = mv_args(4'd5, 8'd96, 1'b1, 1'b0, 1'b0, 1'b0, A_QKV, QKV_W + l96, QKV_B + l96);
                sub_arg1 = scale;
            end
            ST_ATTN: begin
                sub_kind = CMD_ATTENTION;
                sub_arg0 = {48'd0, t, 6'd0, it};
            end
            ST_LNPN: begin
                sub_kind = CMD_LAYERNORM;
                sub_arg0 = ln_args(4'd5, A_ATT, 1'b1, 9'd0, 1'b0, 14'd0, 14'd0);
            end
            ST_BETA_PROJ: begin sub_is_dbg = 1'b1; sub_dbg_address = BETAS + 14'd3 + l_it; end
            ST_MV_PROJ: begin
                sub_kind = CMD_MATVEC;
                sub_arg0 = mv_args(4'd5, 8'd32, 1'b1, 1'b0, 1'b1, 1'b0, A_X, PROJ_W + l32, PROJ_B + l32);
                sub_arg1 = scale;
            end
            ST_LN2: begin
                sub_kind = CMD_LAYERNORM;
                sub_arg0 = ln_args(4'd5, A_X, 1'b0, A_H, 1'b1, LN2_W + l32, LN2_B + l32);
            end
            ST_BETA_FC1: begin sub_is_dbg = 1'b1; sub_dbg_address = BETAS + 14'd6 + l_it; end
            ST_MV_FC1: begin
                sub_kind = CMD_MATVEC;
                sub_arg0 = mv_args(4'd5, 8'd128, 1'b1, 1'b1, 1'b0, 1'b0, A_TMP, FC1_W + l128, FC1_B + l128);
                sub_arg1 = scale;
            end
            ST_LNTN: begin
                sub_kind = CMD_LAYERNORM;
                sub_arg0 = ln_args(4'd7, A_TMP, 1'b1, 9'd0, 1'b0, 14'd0, 14'd0);
            end
            ST_BETA_FC2: begin sub_is_dbg = 1'b1; sub_dbg_address = BETAS + 14'd9 + l_it; end
            ST_QZ_FC2: begin
                sub_kind = CMD_QUANTIZE;
                sub_arg0 = 64'd7;
                sub_arg1 = beta;
            end
            ST_MV_FC2: begin
                sub_kind = CMD_MATVEC;
                sub_arg0 = mv_args(4'd7, 8'd32, 1'b1, 1'b0, 1'b1, 1'b0, A_X, FC2_W + l128, FC2_B + l32);
                sub_arg1 = scale;
            end
            ST_LNF: begin
                sub_kind = CMD_LAYERNORM;
                sub_arg0 = ln_args(4'd5, A_X, 1'b0, A_H, 1'b1, LNF_W, LNF_B);
            end
            ST_BETA_HEAD: begin sub_is_dbg = 1'b1; sub_dbg_address = BETAS + 14'd12; end
            ST_MV_HEAD: begin
                sub_kind = CMD_MATVEC;
                sub_arg0 = mv_args(4'd5, 8'd17, 1'b0, 1'b0, 1'b0, 1'b1, {3'd0, S_LOGITS[5:0]}, HEAD_W, 14'd0);
                sub_arg1 = scale;
            end
            ST_LOGITS: begin
                sub_is_dbg = 1'b1;
                sub_dbg_space = SPACE_S;
                sub_dbg_address = S_LOGITS + {9'd0, k};
            end
            default: ;
        endcase
    end

    wire step_is_ln = (step == ST_LN1) || (step == ST_LN1N) || (step == ST_LNPN) || (step == ST_LN2) ||
                      (step == ST_LN2N) || (step == ST_LNTN) || (step == ST_LNF) || (step == ST_LNFN);
    wire step_is_qz = (step == ST_QZ_QKV) || (step == ST_QZ_PROJ) || (step == ST_QZ_FC1) ||
                      (step == ST_QZ_FC2) || (step == ST_QZ_HEAD);

    // -------------------------------------------------------------- muxing
    always_comb begin
        eng_cmd_valid = seq_busy ? (wstate == W_CMD_ISSUE) : (cmd_valid && !is_seq_kind);
        eng_cmd_kind = seq_busy ? sub_kind : cmd_kind;
        eng_cmd_op = seq_busy ? 3'd0 : cmd_op;
        eng_cmd_arg0 = seq_busy ? sub_arg0 : cmd_arg0;
        eng_cmd_arg1 = seq_busy ? sub_arg1 : cmd_arg1;
        eng_cmd_arg2 = seq_busy ? 64'd0 : cmd_arg2;
        eng_cmd_arg3 = seq_busy ? 64'd0 : cmd_arg3;
        cmd_ready = !seq_busy && eng_cmd_ready;
        // the host's debug access waits while the sequencer runs, and is not
        // accepted alongside a TOKEN or RUN the core does not see
        eng_dbg_valid = seq_busy ? (wstate == W_DBG_ISSUE) : (dbg_valid && !(cmd_valid && is_seq_kind));
        eng_dbg_write = seq_busy ? 1'b0 : dbg_write;
        eng_dbg_space = seq_busy ? sub_dbg_space : dbg_space;
        eng_dbg_address = seq_busy ? sub_dbg_address : dbg_address;
        eng_dbg_wdata = dbg_wdata;
        dbg_ready = seq_busy ? 1'b0 : eng_dbg_ready;
        dbg_done = seq_busy ? 1'b0 : eng_dbg_done;
        dbg_rdata = eng_dbg_rdata;
        // results: the sequencer's while it owns the port, else the core's
        cmd_done = seq_owns ? seq_done : eng_cmd_done;
        cmd_fault = seq_owns ? seq_fault : eng_cmd_fault;
        cmd_fault_code = seq_owns ? seq_fault_code : eng_cmd_fault_code;
        cmd_degenerate = seq_owns ? seq_degenerate : eng_cmd_degenerate;
        cmd_result_lo = seq_owns ? seq_result_lo : eng_cmd_result_lo;
        cmd_result_hi = seq_owns ? seq_result_hi : eng_cmd_result_hi;
        cmd_aux = seq_owns ? seq_aux : eng_cmd_aux;
        cmd_cycles = seq_owns ? seq_cycles : eng_cmd_cycles;
        busy = seq_busy || eng_busy;
    end

    // ------------------------------------------------------------- control
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            wstate <= W_IDLE;
            seq_owns <= 1'b0;
            seq_done <= 1'b0;
            seq_fault <= 1'b0;
            seq_fault_code <= 4'd0;
            seq_degenerate <= 1'b0;
            seq_result_lo <= 64'd0;
            seq_result_hi <= 64'd0;
            seq_aux <= 64'd0;
            seq_cycles <= 64'd0;
            is_run <= 1'b0;
            step <= 5'd0;
            it <= 2'd0;
            k <= 5'd0;
            tok <= 5'd0;
            sig <= 3'd0;
            seg <= 3'd0;
            t <= 8'd0;
            beta <= 64'd0;
            scale <= 64'd0;
            logit1 <= 64'd0;
            logit2 <= 64'd0;
            chk <= 64'd0;
            a <= 64'd0;
            b <= 64'd0;
            r <= 64'd0;
            op_tok <= 5'd0;
            n <= 7'd0;
            i <= 6'd0;
            phase <= 2'd0;
            rbit <= 1'b0;
            tokens <= 8'd0;
        end else begin
            seq_done <= 1'b0;
            if (seq_busy) seq_cycles <= seq_cycles + 64'd1;
            case (wstate)
                W_IDLE: begin
                    if (accept) begin
                        seq_owns <= is_seq_kind;
                        if (is_seq_kind) begin
                            seq_fault <= 1'b0;
                            seq_fault_code <= 4'd0;
                            seq_degenerate <= 1'b0;
                            seq_cycles <= 64'd0;
                            chk <= 64'd0;
                            tokens <= 8'd0;
                            step <= ST_EMBED;
                            it <= 2'd0;
                            k <= 5'd0;
                            if (cmd_kind == CMD_TOKEN) begin
                                is_run <= 1'b0;
                                tok <= cmd_arg0[4:0];
                                sig <= cmd_arg0[10:8];
                                seg <= cmd_arg0[18:16];
                                t <= cmd_arg0[31:24];
                                wstate <= W_STEP;
                            end else begin
                                is_run <= 1'b1;
                                a <= cmd_arg0;
                                b <= cmd_arg1;
                                op_tok <= cmd_arg2[4:0];
                                n <= cmd_arg2[14:8];
                                i <= 6'd0;
                                phase <= 2'd0;
                                t <= 8'd0;
                                r <= 64'd0;
                                if (cmd_arg2[14:8] == 7'd0 || cmd_arg2[14:8] > 7'd64) begin
                                    seq_fault <= 1'b1;
                                    seq_fault_code <= FAULT_SHAPE;
                                    seq_result_lo <= 64'd0;
                                    seq_result_hi <= 64'd0;
                                    seq_aux <= 64'd0;
                                    wstate <= W_DONE;
                                end else begin
                                    wstate <= W_TOKEN_START;
                                end
                            end
                        end
                    end
                end
                W_TOKEN_START: begin
                    case (phase)
                        2'd0: begin tok <= op_tok; sig <= SIG_NONE; seg <= SEG_OP; end
                        2'd1: begin tok <= BIT0 + {4'd0, a[i]}; sig <= {1'b0, i[1:0]}; seg <= SEG_A; end
                        2'd2: begin tok <= BIT0 + {4'd0, b[i]}; sig <= {1'b0, i[1:0]}; seg <= SEG_B; end
                        default: begin tok <= BIT0 + {4'd0, rbit}; sig <= {1'b0, i[1:0]}; seg <= SEG_R; end
                    endcase
                    step <= ST_EMBED;
                    it <= 2'd0;
                    k <= 5'd0;
                    wstate <= W_STEP;
                end
                W_STEP: wstate <= sub_is_dbg ? W_DBG_ISSUE : W_CMD_ISSUE;
                W_CMD_ISSUE: if (eng_cmd_ready) wstate <= W_CMD_WAIT;
                W_CMD_WAIT: begin
                    if (eng_cmd_done) begin
                        if (eng_cmd_fault) begin
                            seq_fault <= 1'b1;
                            seq_fault_code <= eng_cmd_fault_code;
                            seq_result_lo <= is_run ? r : logit1;
                            seq_result_hi <= {56'd0, tokens};
                            seq_aux <= chk;
                            wstate <= W_DONE;
                        end else begin
                            if (step_is_qz) scale <= eng_cmd_result_hi;
                            if (step_is_ln && eng_cmd_degenerate) seq_degenerate <= 1'b1;
                            wstate <= W_ADVANCE;
                        end
                    end
                end
                W_DBG_ISSUE: if (eng_dbg_ready) wstate <= W_DBG_WAIT;
                W_DBG_WAIT: begin
                    if (eng_dbg_done) begin
                        if (step == ST_LOGITS) begin
                            chk <= {chk[62:0], chk[63]} ^ eng_dbg_rdata;
                            if (k == 5'd1) logit1 <= eng_dbg_rdata;
                            if (k == 5'd2) logit2 <= eng_dbg_rdata;
                            if (k == 5'd16) begin
                                wstate <= W_TOKEN_END;
                            end else begin
                                k <= k + 5'd1;
                                wstate <= W_STEP;
                            end
                        end else begin
                            beta <= eng_dbg_rdata;
                            wstate <= W_ADVANCE;
                        end
                    end
                end
                W_ADVANCE: begin
                    if (step == ST_MV_FC2) begin
                        if (it == 2'd2) begin
                            step <= ST_LNF;
                        end else begin
                            it <= it + 2'd1;
                            step <= ST_LN1;
                        end
                    end else if (step == ST_MV_HEAD) begin
                        k <= 5'd0;
                        step <= ST_LOGITS;
                    end else begin
                        step <= step + 5'd1;
                    end
                    wstate <= W_STEP;
                end
                W_TOKEN_END: begin
                    tokens <= tokens + 8'd1;
                    t <= t + 8'd1;
                    if (!is_run) begin
                        seq_result_lo <= logit1;
                        seq_result_hi <= logit2;
                        seq_aux <= chk;
                        wstate <= W_DONE;
                    end else begin
                        case (phase)
                            2'd0: begin phase <= 2'd1; wstate <= W_TOKEN_START; end
                            2'd1: begin phase <= 2'd2; wstate <= W_TOKEN_START; end
                            2'd2: begin
                                rbit <= ($signed(logit2) > $signed(logit1));
                                r[i] <= ($signed(logit2) > $signed(logit1));
                                phase <= 2'd3;
                                wstate <= W_TOKEN_START;
                            end
                            default: begin
                                if ({1'b0, i} + 7'd1 == n) begin
                                    seq_result_lo <= r;
                                    seq_result_hi <= {56'd0, tokens + 8'd1};
                                    seq_aux <= chk;
                                    wstate <= W_DONE;
                                end else begin
                                    i <= i + 6'd1;
                                    phase <= 2'd1;
                                    wstate <= W_TOKEN_START;
                                end
                            end
                        endcase
                    end
                end
                W_DONE: begin
                    seq_done <= 1'b1;
                    wstate <= W_IDLE;
                end
                default: wstate <= W_IDLE;
            endcase
        end
    end
endmodule

`default_nettype wire
