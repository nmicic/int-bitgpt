// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The protocol device core of PROTOCOL.md: version negotiation, the five
// device states, the eight-step validation precedence, the replay slot, and
// the assembly of every device-to-host frame.  It sits between
// bitgpt_frame_rx/bitgpt_frame_tx below and bitgpt_model_loader and
// bitgpt_run_ctrl beside it, and holds no datapath of its own.
//
// PRECEDENCE.  PROTOCOL.md:1124-1142 fixes the order in which a frame is
// judged, and the whole decision is one ordered if/else chain in `decide`
// below, in exactly that order:
//
//   1 frame well-formedness  -- bitgpt_frame_rx, never reaches here
//   2 ERR_BAD_TYPE
//   3 ERR_BAD_LENGTH
//   4 ERR_VERSION, then ERR_NOT_NEGOTIATED
//   5 ERR_BAD_RUN_ID, then RUN replay/reuse and the ABORT target table
//   6 ERR_BAD_STATE, of which BUSY is the RUNNING case
//   7 payload validation in field order
//   8 ERR_INTERNAL, which is the run controller's terminal response
//
// HELLO, STATUS and RESET are answered in every state and whether or not the
// latch is set (:688-690); the latch itself records *negotiated*, is set only
// by a HELLO whose major matches, and is cleared by a differing major, by
// RESET and by power-on (:1497-1501).
//
// REPLAY SLOT.  One transaction key -- run_id, op, width, a, b -- plus the
// originating SEQ, an outcome and the stored terminal payload (:768-800).
// Identity is the run_id alone; the other key fields are a consistency check
// answering ERR_RUN_ID_REUSE.  The slot is emptied by RESET and by any
// accepted MODEL_BEGIN (:855-858), which is what makes the two "unreachable,
// slot empty" cells of the command matrix unreachable (:736-745).
//
// REPLY ORDERING.  bitgpt_frame_tx ignores `send` while busy and a frame that
// has begun serialization always finishes (:937-939), so replies are queued in
// two single-entry slots -- one for the frame being answered, one for a
// terminal RESULT or ERR_INTERNAL -- and one writer drains them.  The command
// reply wins a tie, because the host is blocked on it by the stop-and-wait
// rule (:914-919) while the terminal response has no deadline; the loser
// follows on the next free transmitter.
//
// TOKEN INDEX.  PROTOCOL.md:314 gives BUSY a token index and :411-412 makes
// STATUS_REP's token index canonical zero unless the outcome is PENDING; the
// host may poll it for progress (:1352, :1362).  The value arrives as
// `run_token`, the RUN controller's view of the sequencer's in-flight token
// counter, already zeroed outside RUNNING.  It is NOT read live into the reply
// vector: the writer serialises `v_sel` a byte at a time (w_byte below), so a
// counter that advanced mid-reply would tear across the four bytes.  It is
// latched instead into cmd_st_token on the one edge that requests a command
// reply -- the same edge the other cmd_st_* fields are captured, which is also
// the edge a BUSY is requested -- and masked there to the two cases the
// protocol allows a non-zero index: the captured state is RUNNING and the
// captured outcome is PENDING.  Every other reply carries zero.
module bitgpt_protocol_core #(
    parameter [7:0]   PROTO_MAJOR    = 8'h01,
    parameter [7:0]   PROTO_MINOR    = 8'h00,
    parameter [63:0]  BUILD_ID       = 64'h0,
    parameter [63:0]  FINGERPRINT    = 64'h0,
    parameter [31:0]  IMAGE_LENGTH   = 32'd27312,
    parameter [255:0] IMAGE_SHA256   = 256'h0,
    parameter [15:0]  MAX_CHUNK_DATA = 16'd246,
    parameter [31:0]  CLOCK_HZ       = 32'd50000000,
    parameter [31:0]  BAUD           = 32'd115200
) (
    input  wire         clk,
    input  wire         rst_n,

    // frame receiver
    input  wire         frame_valid,
    input  wire [7:0]   frame_type,
    input  wire [7:0]   frame_seq,
    input  wire [15:0]  frame_len,
    output logic        frame_consume,
    output logic [7:0]  core_pay_addr,
    input  wire [7:0]   pay_data,

    // frame transmitter
    output logic        tx_wr_en,
    output logic [6:0]  tx_wr_addr,
    output logic [7:0]  tx_wr_data,
    output logic        tx_send,
    output logic [7:0]  tx_type,
    output logic [7:0]  tx_seq,
    output logic [7:0]  tx_len,
    input  wire         tx_busy,

    // model loader
    output logic        ld_begin,
    output logic        ld_chunk,
    output logic        ld_verify,
    output logic        ld_end,
    output logic        ld_discard,
    output logic [7:0]  ld_chunk_len,
    output wire  [31:0] ld_verify_offset,
    input  wire         ld_done,
    input  wire         ld_match,
    input  wire         ld_verdict_pass,
    input  wire [3:0]   ld_verdict_flags,
    input  wire [31:0]  ld_bytes_received,

    // run controller
    output logic        run_start,
    output wire  [4:0]  run_op_tok,
    output wire  [6:0]  run_width,
    output wire  [63:0] run_a,
    output wire  [63:0] run_b,
    output logic        run_abandon,
    input  wire         run_done,
    input  wire         run_fault,
    input  wire [3:0]   run_fault_code,
    input  wire         run_degenerate,
    input  wire [63:0]  run_result,
    input  wire [31:0]  run_tokens,
    input  wire [31:0]  run_token,    // in-flight token index, 0 outside RUNNING
    input  wire [63:0]  run_cycles,

    output logic [2:0]  dev_state,
    output logic        last_err
);

    // ---------------------------------------------------------------- codes
    localparam [7:0] T_HELLO = 8'h01, T_MODEL_BEGIN = 8'h02, T_MODEL_CHUNK = 8'h03,
                     T_MODEL_END = 8'h04, T_RUN = 8'h05, T_STATUS = 8'h06,
                     T_RESET = 8'h07, T_ABORT = 8'h08;
    localparam [7:0] R_HELLO_ACK = 8'h81, R_ACK = 8'h82, R_RESULT = 8'h83,
                     R_STATUS_REP = 8'h84, R_ERR = 8'h85, R_BUSY = 8'h86;
    localparam [7:0] E_VERSION = 8'h01, E_BAD_TYPE = 8'h02, E_BAD_LENGTH = 8'h03,
                     E_BAD_STATE = 8'h04, E_BAD_OFFSET = 8'h05, E_IMAGE_LENGTH = 8'h06,
                     E_IMAGE_HASH = 8'h07, E_FINGERPRINT = 8'h08, E_BAD_OP = 8'h09,
                     E_BAD_WIDTH = 8'h0A, E_OPERAND_RANGE = 8'h0B, E_NO_RUN = 8'h0C,
                     E_INTERNAL = 8'h0D, E_IMAGE_IDENTITY = 8'h0E, E_RUN_ENDED = 8'h0F,
                     E_RUN_ID_REUSE = 8'h10, E_NOT_NEGOTIATED = 8'h11, E_BAD_RUN_ID = 8'h12;
    localparam [2:0] ST_IDLE = 3'd0, ST_LOADING = 3'd1, ST_READY = 3'd2,
                     ST_RUNNING = 3'd3, ST_FAULT = 3'd4;
    localparam [2:0] OC_EMPTY = 3'd0, OC_PENDING = 3'd1, OC_RESULT = 3'd2,
                     OC_ERR = 3'd3, OC_ABORTED = 3'd4;
    localparam [2:0] RK_NONE = 3'd0, RK_HELLO_ACK = 3'd1, RK_ACK = 3'd2,
                     RK_RESULT = 3'd3, RK_STATUS = 3'd4, RK_ERR = 3'd5, RK_BUSY = 3'd6;
    localparam [1:0] LK_BEGIN = 2'd0, LK_CHUNK = 2'd1, LK_END = 2'd2,
                     LK_VERIFY = 2'd3;

    // ERR_INTERNAL subcodes, PROTOCOL.md:508-516.
    localparam [15:0] SUB_DIV0 = 16'h0001, SUB_IMAGE_READ = 16'h0005,
                      SUB_UNSPEC = 16'h00FF;

    // ------------------------------------------------------------ registers
    logic        negotiated;
    logic [31:0] slot_run_id;
    logic [7:0]  slot_op;
    logic [7:0]  slot_width;
    logic [63:0] slot_a;
    logic [63:0] slot_b;
    logic [7:0]  slot_seq;
    logic [2:0]  slot_outcome;
    logic [7:0]  slot_flags;
    logic [63:0] slot_result;
    logic [31:0] slot_tokens;
    logic [63:0] slot_cycles;
    logic [15:0] slot_subcode;

    logic [7:0]  pfx [0:21];
    logic [4:0]  pf_idx;
    logic [4:0]  pf_n;
    logic [1:0]  load_kind;

    typedef enum logic [2:0] {
        C_IDLE, C_FETCH_ADDR, C_FETCH_TAKE, C_DECIDE, C_LOAD, C_WAITTX, C_CONSUME
    } cstate_t;
    cstate_t cstate;

    // ------------------------------------------------------- payload fields
    wire [7:0]  p_major   = pfx[0];
    wire [31:0] p_word0   = {pfx[0], pfx[1], pfx[2], pfx[3]};
    wire [7:0]  p_op      = pfx[4];
    wire [7:0]  p_width   = pfx[5];
    wire [63:0] p_a       = {pfx[6],  pfx[7],  pfx[8],  pfx[9],
                             pfx[10], pfx[11], pfx[12], pfx[13]};
    wire [63:0] p_b       = {pfx[14], pfx[15], pfx[16], pfx[17],
                             pfx[18], pfx[19], pfx[20], pfx[21]};

    wire type_known = (frame_type >= T_HELLO) && (frame_type <= T_ABORT);

    logic len_ok;
    always_comb begin
        case (frame_type)
            T_HELLO:       len_ok = (frame_len == 16'd2);
            T_MODEL_BEGIN: len_ok = (frame_len == 16'd36);
            T_MODEL_CHUNK: len_ok = (frame_len >= 16'd5) &&
                                    (frame_len <= (16'd4 + MAX_CHUNK_DATA));
            T_MODEL_END:   len_ok = (frame_len == 16'd0);
            T_RUN:         len_ok = (frame_len == 16'd22);
            T_STATUS:      len_ok = (frame_len == 16'd0);
            T_RESET:       len_ok = (frame_len == 16'd0);
            T_ABORT:       len_ok = (frame_len == 16'd4);
            default:       len_ok = 1'b0;
        endcase
    end

    // How many payload bytes the decision needs, clamped to the frame.
    logic [4:0] need;
    always_comb begin
        case (frame_type)
            T_HELLO:       need = 5'd2;
            T_MODEL_BEGIN: need = 5'd4;
            T_MODEL_CHUNK: need = 5'd4;
            T_RUN:         need = 5'd22;
            T_ABORT:       need = 5'd4;
            default:       need = 5'd0;
        endcase
    end
    wire [4:0] pf_want = (frame_len < {11'd0, need}) ? frame_len[4:0] : need;

    // RUN payload validation, PROTOCOL.md:244-248, :265-270, :274-276.
    wire op_ok = (p_op >= 8'h20) && (p_op <= 8'h24);
    logic [4:0] op_tok;
    always_comb begin
        case (p_op)
            8'h20:   op_tok = 5'd4;
            8'h21:   op_tok = 5'd5;
            8'h22:   op_tok = 5'd6;
            8'h23:   op_tok = 5'd10;
            default: op_tok = 5'd11;
        endcase
    end
    wire width_ok = (p_width >= 8'd1) && (p_width <= 8'd64);
    wire [63:0] wmask = (p_width >= 8'd64) ? {64{1'b1}}
                                           : ((64'd1 << p_width[5:0]) - 64'd1);
    wire operand_ok = (((p_a & ~wmask) == 64'd0) && ((p_b & ~wmask) == 64'd0));

    // MODEL_CHUNK bounds, PROTOCOL.md:995-1011.  data_len is LEN - 4 and the
    // exclusive end is formed at 64 bits so an offset near 2^32 cannot wrap
    // back into range (PROTOCOL.md:1002-1003).
    wire [15:0] chunk_data_len = frame_len - 16'd4;
    wire [63:0] chunk_end = {32'd0, p_word0} + {48'd0, chunk_data_len};
    wire chunk_fits   = (chunk_end <= {32'd0, IMAGE_LENGTH});

    // Repeated-chunk recognition, PROTOCOL.md:1249-1266.  The declared offset
    // is compared with the expected next offset three ways: above it is a gap,
    // equal to it is the next chunk, below it is a retransmission.  A
    // retransmission is bound-tested against what has actually been received
    // BEFORE any read is attempted (PROTOCOL.md:1255-1258).
    wire chunk_ahead  = (p_word0 > ld_bytes_received);
    wire chunk_repeat = (p_word0 < ld_bytes_received);
    wire chunk_within = (chunk_end <= {32'd0, ld_bytes_received});
    assign ld_verify_offset = p_word0;

    // Replay slot matching, PROTOCOL.md:777-782.
    wire slot_held     = (slot_outcome != OC_EMPTY);
    wire run_is_repeat = slot_held && (p_word0 == slot_run_id);
    wire run_key_match = (p_op == slot_op) && (p_width == slot_width) &&
                         (p_a == slot_a) && (p_b == slot_b);

    assign run_op_tok = op_tok;
    assign run_width  = p_width[6:0];
    assign run_a      = p_a;
    assign run_b      = p_b;

    // ------------------------------------------------------- the decision
    logic [2:0]  d_kind;
    logic [7:0]  d_err_code;
    logic [15:0] d_err_detail;
    logic [31:0] d_err_run;
    logic        d_to_loader;
    logic [1:0]  d_load_kind;
    logic        d_set_state;
    logic [2:0]  d_next_state;
    logic        d_set_negot;
    logic        d_clr_negot;
    logic        d_slot_clear;
    logic        d_slot_commit;
    logic        d_slot_abort;
    logic        d_abandon;
    logic        d_run_start;
    logic        d_replayed;
    logic        d_discard;

    always_comb begin
        d_kind       = RK_ERR;
        d_err_code   = 8'd0;
        d_err_detail = 16'd0;
        d_err_run    = 32'd0;
        d_to_loader  = 1'b0;
        d_load_kind  = LK_BEGIN;
        d_set_state  = 1'b0;
        d_next_state = dev_state;
        d_set_negot  = 1'b0;
        d_clr_negot  = 1'b0;
        d_slot_clear = 1'b0;
        d_slot_commit= 1'b0;
        d_slot_abort = 1'b0;
        d_abandon    = 1'b0;
        d_run_start  = 1'b0;
        d_replayed   = 1'b0;
        d_discard    = 1'b0;

        if (!type_known) begin                                      // step 2
            d_err_code   = E_BAD_TYPE;
            d_err_detail = {8'd0, frame_type};
        end else if (!len_ok) begin                                 // step 3
            d_err_code   = E_BAD_LENGTH;
            d_err_detail = frame_len;
        end else if (frame_type == T_HELLO) begin                   // step 4
            if (p_major == PROTO_MAJOR) begin
                d_kind      = RK_HELLO_ACK;
                d_set_negot = 1'b1;
            end else begin
                d_err_code  = E_VERSION;
                d_clr_negot = 1'b1;
            end
        end else if (frame_type == T_STATUS) begin
            d_kind = RK_STATUS;
        end else if (frame_type == T_RESET) begin
            d_kind       = RK_ACK;
            d_set_state  = 1'b1;
            d_next_state = ST_IDLE;
            d_clr_negot  = 1'b1;
            d_slot_clear = 1'b1;
            d_discard    = 1'b1;
            d_abandon    = (dev_state == ST_RUNNING);
        end else if (!negotiated) begin
            d_err_code = E_NOT_NEGOTIATED;
        end else if (frame_type == T_RUN) begin                     // step 5
            if (p_word0 == 32'd0) begin
                d_err_code = E_BAD_RUN_ID;
            end else if (run_is_repeat) begin
                if (!run_key_match) begin
                    d_err_code = E_RUN_ID_REUSE;
                    d_err_run  = slot_run_id;
                end else begin
                    case (slot_outcome)
                        OC_PENDING: d_kind = RK_ACK;
                        OC_ABORTED: d_kind = RK_ACK;
                        OC_RESULT: begin
                            d_kind     = RK_RESULT;
                            d_replayed = 1'b1;
                        end
                        default: begin
                            d_err_code   = E_INTERNAL;
                            d_err_detail = slot_subcode;
                            d_err_run    = slot_run_id;
                        end
                    endcase
                end
            end else if (dev_state == ST_RUNNING) begin             // step 6
                d_kind = RK_BUSY;
            end else if (dev_state != ST_READY) begin
                d_err_code = E_BAD_STATE;
            end else if (!op_ok) begin                              // step 7
                d_err_code   = E_BAD_OP;
                d_err_detail = {8'd0, p_op};
            end else if (!width_ok) begin
                d_err_code   = E_BAD_WIDTH;
                d_err_detail = {8'd0, p_width};
            end else if (!operand_ok) begin
                d_err_code = E_OPERAND_RANGE;
            end else begin
                d_kind        = RK_ACK;
                d_slot_commit = 1'b1;
                d_run_start   = 1'b1;
                d_set_state   = 1'b1;
                d_next_state  = ST_RUNNING;
            end
        end else if (frame_type == T_ABORT) begin                   // step 5
            if (p_word0 == 32'd0) begin
                d_err_code = E_BAD_RUN_ID;
            end else if (slot_held && (p_word0 == slot_run_id)) begin
                case (slot_outcome)
                    OC_PENDING: begin
                        d_kind       = RK_ACK;
                        d_abandon    = 1'b1;
                        d_slot_abort = 1'b1;
                        d_set_state  = 1'b1;
                        d_next_state = ST_READY;
                    end
                    OC_ABORTED: d_kind = RK_ACK;
                    default: begin
                        d_err_code = E_RUN_ENDED;
                        d_err_run  = slot_run_id;
                    end
                endcase
            end else begin
                d_err_code = E_NO_RUN;
            end
        end else if (dev_state == ST_RUNNING) begin                 // step 6
            d_kind = RK_BUSY;
        end else if (frame_type == T_MODEL_BEGIN) begin
            if (dev_state == ST_FAULT) begin
                d_err_code = E_BAD_STATE;
            end else if (p_word0 != IMAGE_LENGTH) begin             // step 7
                d_err_code = E_IMAGE_IDENTITY;
            end else begin
                d_to_loader  = 1'b1;
                d_load_kind  = LK_BEGIN;
                d_set_state  = 1'b1;
                d_next_state = ST_LOADING;
                d_slot_clear = 1'b1;
            end
        end else if (frame_type == T_MODEL_CHUNK) begin
            if (dev_state != ST_LOADING) begin
                d_err_code = E_BAD_STATE;
            end else if (chunk_ahead) begin                        // step 7
                // A gap.  PROTOCOL.md:1006 and :493: the detail is the low
                // sixteen bits of the expected next offset.  This test
                // precedes the allocation bound, so an offset near 2^32 is
                // ERR_BAD_OFFSET rather than ERR_IMAGE_LENGTH.
                d_err_code   = E_BAD_OFFSET;
                d_err_detail = ld_bytes_received[15:0];
            end else if (chunk_repeat) begin
                if (!chunk_within) begin
                    // Straddles the received prefix: rejected without a read.
                    d_err_code   = E_BAD_OFFSET;
                    d_err_detail = ld_bytes_received[15:0];
                end else begin
                    d_to_loader = 1'b1;
                    d_load_kind = LK_VERIFY;
                end
            end else if (!chunk_fits) begin
                d_err_code   = E_IMAGE_LENGTH;
                d_set_state  = 1'b1;
                d_next_state = ST_IDLE;
                d_discard    = 1'b1;
            end else begin
                d_to_loader = 1'b1;
                d_load_kind = LK_CHUNK;
            end
        end else begin                                              // MODEL_END
            if (dev_state == ST_READY) begin
                d_kind = RK_ACK;
            end else if (dev_state != ST_LOADING) begin
                d_err_code = E_BAD_STATE;
            end else begin
                d_to_loader = 1'b1;
                d_load_kind = LK_END;
            end
        end
    end

    // MODEL_END verdict to error code, in the order bitgpt_model_end_check
    // evaluates the five checks; verdict_flags is
    // {err_image_length, err_image_identity, err_fingerprint, err_image_hash}.
    logic [7:0] end_err_code;
    always_comb begin
        if (ld_verdict_flags[3])      end_err_code = E_IMAGE_LENGTH;
        else if (ld_verdict_flags[2]) end_err_code = E_IMAGE_IDENTITY;
        else if (ld_verdict_flags[1]) end_err_code = E_FINGERPRINT;
        else                          end_err_code = E_IMAGE_HASH;
    end

    // Engine fault code to ERR_INTERNAL subcode.  bitgpt_engine.sv:105-109
    // gives the four-bit space 1 LANE, 2 DIV0, 3 SHAPE, 4 TERNARY, 5 MEMORY,
    // 6 COMMAND.  Only two of them name a subcode PROTOCOL.md:508-516 defines:
    // DIV0 is the zero divisor and MEMORY is the out-of-allocation image read.
    // The rest are unspecified internal contract violations.
    logic [15:0] fault_sub;
    always_comb begin
        case (run_fault_code)
            4'd2:    fault_sub = SUB_DIV0;
            4'd5:    fault_sub = SUB_IMAGE_READ;
            default: fault_sub = SUB_UNSPEC;
        endcase
    end

    // ------------------------------------------------------- reply requests
    logic        cmd_rq;
    logic [2:0]  cmd_kind;
    logic [7:0]  cmd_seq;
    logic        cmd_replayed;
    logic [7:0]  cmd_err_code;
    logic [15:0] cmd_err_detail;
    logic [31:0] cmd_err_run;
    logic [2:0]  cmd_st_state;
    logic        cmd_st_loaded;
    logic [31:0] cmd_st_bytes;
    logic        cmd_st_hash_zero;
    logic [31:0] cmd_st_run;
    logic [2:0]  cmd_st_outcome;
    logic [31:0] cmd_st_token;

    logic        term_rq;
    logic [7:0]  term_seq;
    logic        term_is_err;

    wire model_loaded = (dev_state == ST_READY) || (dev_state == ST_RUNNING) ||
                        (dev_state == ST_FAULT);

    // ------------------------------------------------------- the reply writer
    typedef enum logic [1:0] { W_IDLE, W_WRITE, W_SEND } wstate_t;
    wstate_t     wstate;
    logic [2:0]  w_kind;
    logic [7:0]  w_seq;
    logic [6:0]  w_idx;
    logic        w_from_term;

    logic [7:0] w_len;
    logic [7:0] w_type;
    always_comb begin
        case (w_kind)
            RK_HELLO_ACK: begin w_len = 8'd64; w_type = R_HELLO_ACK;  end
            RK_ACK:       begin w_len = 8'd0;  w_type = R_ACK;        end
            RK_RESULT:    begin w_len = 8'd27; w_type = R_RESULT;     end
            RK_STATUS:    begin w_len = 8'd47; w_type = R_STATUS_REP; end
            RK_ERR:       begin w_len = 8'd7;  w_type = R_ERR;        end
            RK_BUSY:      begin w_len = 8'd4;  w_type = R_BUSY;       end
            default:      begin w_len = 8'd0;  w_type = R_ACK;        end
        endcase
    end

    wire [7:0]  eff_err_code   = w_from_term ? E_INTERNAL   : cmd_err_code;
    wire [15:0] eff_err_detail = w_from_term ? slot_subcode : cmd_err_detail;
    wire [31:0] eff_err_run    = w_from_term ? slot_run_id  : cmd_err_run;
    wire [7:0]  eff_flags      = slot_flags |
                                 {7'd0, (w_from_term ? 1'b0 : cmd_replayed)};

    // Every reply payload is big-endian, so each one is a single vector in
    // wire order and the byte select is one shifter.
    wire [511:0] v_hello  = {PROTO_MAJOR, PROTO_MINOR, BUILD_ID, FINGERPRINT,
                             IMAGE_LENGTH, IMAGE_SHA256, MAX_CHUNK_DATA,
                             CLOCK_HZ, BAUD};
    wire [215:0] v_result = {slot_run_id, slot_op, slot_width, eff_flags,
                             slot_result, slot_tokens, slot_cycles};
    wire [375:0] v_status = {5'd0, cmd_st_state, 7'd0, cmd_st_loaded,
                             cmd_st_bytes,
                             (cmd_st_hash_zero ? 256'd0 : IMAGE_SHA256),
                             cmd_st_token, cmd_st_run, 5'd0, cmd_st_outcome};
    wire [55:0]  v_err    = {eff_err_code, eff_err_detail, eff_err_run};
    wire [31:0]  v_busy   = cmd_st_token;

    logic [511:0] v_sel;
    always_comb begin
        case (w_kind)
            RK_HELLO_ACK: v_sel = v_hello;
            RK_RESULT:    v_sel = {v_result, 296'd0};
            RK_STATUS:    v_sel = {v_status, 136'd0};
            RK_ERR:       v_sel = {v_err, 456'd0};
            RK_BUSY:      v_sel = {v_busy, 480'd0};
            default:      v_sel = 512'd0;
        endcase
    end
    wire [7:0] w_byte = v_sel[511 - 8 * w_idx -: 8];

    wire w_start = (wstate == W_IDLE) && !tx_busy && (cmd_rq || term_rq);
    wire w_take_term = !cmd_rq && term_rq;

    always_comb begin
        tx_wr_en   = (wstate == W_WRITE);
        tx_wr_addr = w_idx;
        tx_wr_data = w_byte;
        tx_send    = (wstate == W_SEND);
        tx_type    = w_type;
        tx_seq     = w_seq;
        tx_len     = w_len;
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            wstate      <= W_IDLE;
            w_kind      <= RK_NONE;
            w_seq       <= 8'd0;
            w_idx       <= 7'd0;
            w_from_term <= 1'b0;
            last_err    <= 1'b0;
        end else begin
            case (wstate)
                W_IDLE: begin
                    if (w_start) begin
                        w_from_term <= w_take_term;
                        w_idx       <= 7'd0;
                        if (w_take_term) begin
                            w_kind <= term_is_err ? RK_ERR : RK_RESULT;
                            w_seq  <= term_seq;
                        end else begin
                            w_kind <= cmd_kind;
                            w_seq  <= cmd_seq;
                        end
                        wstate <= W_WRITE;
                    end
                end
                W_WRITE: begin
                    if (w_len == 8'd0) begin
                        wstate <= W_SEND;
                    end else if ({1'b0, w_idx} == (w_len - 8'd1)) begin
                        wstate <= W_SEND;
                    end else begin
                        w_idx <= w_idx + 7'd1;
                    end
                end
                W_SEND: begin
                    last_err <= (w_kind == RK_ERR);
                    wstate   <= W_IDLE;
                end
                default: wstate <= W_IDLE;
            endcase
        end
    end

    // ----------------------------------------------------- the command path
    always_comb begin
        core_pay_addr = {3'd0, pf_idx};
        ld_chunk_len  = chunk_data_len[7:0];
        ld_begin      = (cstate == C_DECIDE) && !run_done && d_to_loader &&
                        (d_load_kind == LK_BEGIN);
        ld_chunk      = (cstate == C_DECIDE) && !run_done && d_to_loader &&
                        (d_load_kind == LK_CHUNK);
        ld_verify     = (cstate == C_DECIDE) && !run_done && d_to_loader &&
                        (d_load_kind == LK_VERIFY);
        ld_end        = (cstate == C_DECIDE) && !run_done && d_to_loader &&
                        (d_load_kind == LK_END);
        ld_discard    = ((cstate == C_DECIDE) && !run_done && d_discard) ||
                        ((cstate == C_LOAD) && ld_done && (load_kind == LK_END) &&
                         !ld_verdict_pass);
        run_start     = (cstate == C_DECIDE) && !run_done && d_run_start;
        run_abandon   = (cstate == C_DECIDE) && !run_done && d_abandon;
        frame_consume = (cstate == C_CONSUME);
    end

    integer i;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            cstate           <= C_IDLE;
            pf_idx           <= 5'd0;
            pf_n             <= 5'd0;
            load_kind        <= LK_BEGIN;
            negotiated       <= 1'b0;
            dev_state        <= ST_IDLE;
            slot_run_id      <= 32'd0;
            slot_op          <= 8'd0;
            slot_width       <= 8'd0;
            slot_a           <= 64'd0;
            slot_b           <= 64'd0;
            slot_seq         <= 8'd0;
            slot_outcome     <= OC_EMPTY;
            slot_flags       <= 8'd0;
            slot_result      <= 64'd0;
            slot_tokens      <= 32'd0;
            slot_cycles      <= 64'd0;
            slot_subcode     <= 16'd0;
            cmd_rq           <= 1'b0;
            cmd_kind         <= RK_NONE;
            cmd_seq          <= 8'd0;
            cmd_replayed     <= 1'b0;
            cmd_err_code     <= 8'd0;
            cmd_err_detail   <= 16'd0;
            cmd_err_run      <= 32'd0;
            cmd_st_state     <= ST_IDLE;
            cmd_st_loaded    <= 1'b0;
            cmd_st_bytes     <= 32'd0;
            cmd_st_hash_zero <= 1'b1;
            cmd_st_run       <= 32'd0;
            cmd_st_outcome   <= OC_EMPTY;
            cmd_st_token     <= 32'd0;
            term_rq          <= 1'b0;
            term_seq         <= 8'd0;
            term_is_err      <= 1'b0;
            for (i = 0; i < 22; i = i + 1)
                pfx[i] <= 8'd0;
        end else begin
            // --- the writer taking a request
            if (w_start) begin
                if (w_take_term) term_rq <= 1'b0;
                else             cmd_rq  <= 1'b0;
            end

            // --- step 8: the run controller's terminal response
            if (run_done) begin
                slot_flags  <= {6'd0, run_degenerate, 1'b0};
                slot_result <= run_result;
                slot_tokens <= run_tokens;
                slot_cycles <= run_cycles;
                if (run_fault) begin
                    slot_outcome <= OC_ERR;
                    slot_subcode <= fault_sub;
                    dev_state    <= ST_FAULT;
                end else begin
                    slot_outcome <= OC_RESULT;
                    dev_state    <= ST_READY;
                end
                term_rq     <= 1'b1;
                term_seq    <= slot_seq;
                term_is_err <= run_fault;
            end

            // --- the frame being answered
            case (cstate)
                C_IDLE: begin
                    if (frame_valid) begin
                        pf_n   <= pf_want;
                        pf_idx <= 5'd0;
                        cstate <= (pf_want == 5'd0) ? C_DECIDE : C_FETCH_ADDR;
                    end
                end
                C_FETCH_ADDR: cstate <= C_FETCH_TAKE;
                C_FETCH_TAKE: begin
                    pfx[pf_idx] <= pay_data;
                    if (pf_idx + 5'd1 == pf_n) begin
                        cstate <= C_DECIDE;
                    end else begin
                        pf_idx <= pf_idx + 5'd1;
                        cstate <= C_FETCH_ADDR;
                    end
                end
                C_DECIDE: begin
                    // A terminal response landing on this very edge wins: the
                    // decision is recomputed next cycle against the settled
                    // slot, which is what makes the abort/completion race of
                    // PROTOCOL.md:889-895 decidable rather than ambiguous.
                    if (!run_done) begin
                        if (d_set_negot) negotiated <= 1'b1;
                        if (d_clr_negot) negotiated <= 1'b0;
                        if (d_set_state) dev_state  <= d_next_state;
                        if (d_slot_clear) begin
                            slot_run_id  <= 32'd0;
                            slot_outcome <= OC_EMPTY;
                            slot_subcode <= 16'd0;
                        end
                        if (d_slot_abort) slot_outcome <= OC_ABORTED;
                        if (d_slot_commit) begin
                            slot_run_id  <= p_word0;
                            slot_op      <= p_op;
                            slot_width   <= p_width;
                            slot_a       <= p_a;
                            slot_b       <= p_b;
                            slot_seq     <= frame_seq;
                            slot_outcome <= OC_PENDING;
                            slot_flags   <= 8'd0;
                            slot_subcode <= 16'd0;
                        end
                        if (d_to_loader) begin
                            load_kind <= d_load_kind;
                            cstate    <= C_LOAD;
                        end else begin
                            cmd_rq         <= 1'b1;
                            cmd_seq        <= frame_seq;
                            cmd_kind       <= d_kind;
                            cmd_replayed   <= d_replayed;
                            cmd_err_code   <= d_err_code;
                            cmd_err_detail <= d_err_detail;
                            cmd_err_run    <= d_err_run;
                            cmd_st_state     <= dev_state;
                            cmd_st_loaded    <= model_loaded;
                            cmd_st_bytes     <= (dev_state == ST_IDLE)    ? 32'd0 :
                                                (dev_state == ST_LOADING) ? ld_bytes_received
                                                                          : IMAGE_LENGTH;
                            cmd_st_hash_zero <= (dev_state == ST_IDLE) ||
                                                (dev_state == ST_LOADING);
                            cmd_st_run       <= (slot_outcome == OC_EMPTY) ? 32'd0
                                                                           : slot_run_id;
                            cmd_st_outcome   <= slot_outcome;
                            cmd_st_token     <= ((dev_state == ST_RUNNING) &&
                                                 (slot_outcome == OC_PENDING))
                                                ? run_token : 32'd0;
                            cstate           <= C_WAITTX;
                        end
                    end
                end
                C_LOAD: begin
                    if (ld_done) begin
                        cmd_rq       <= 1'b1;
                        cmd_seq      <= frame_seq;
                        cmd_replayed <= 1'b0;
                        if (load_kind == LK_END) begin
                            if (ld_verdict_pass) begin
                                cmd_kind  <= RK_ACK;
                                dev_state <= ST_READY;
                            end else begin
                                cmd_kind       <= RK_ERR;
                                cmd_err_code   <= end_err_code;
                                cmd_err_detail <= 16'd0;
                                cmd_err_run    <= 32'd0;
                                dev_state      <= ST_IDLE;
                            end
                        end else if (load_kind == LK_VERIFY) begin
                            // PROTOCOL.md:1259-1264: equal bytes re-ACK and
                            // absorb nothing, unequal bytes are ERR_BAD_OFFSET.
                            if (ld_match) begin
                                cmd_kind <= RK_ACK;
                            end else begin
                                cmd_kind       <= RK_ERR;
                                cmd_err_code   <= E_BAD_OFFSET;
                                cmd_err_detail <= ld_bytes_received[15:0];
                                cmd_err_run    <= 32'd0;
                            end
                        end else begin
                            cmd_kind <= RK_ACK;
                        end
                        cstate <= C_WAITTX;
                    end
                end
                C_WAITTX: begin
                    if (!cmd_rq)
                        cstate <= C_CONSUME;
                end
                C_CONSUME: cstate <= C_IDLE;
                default: cstate <= C_IDLE;
            endcase
        end
    end

endmodule

`default_nettype wire
