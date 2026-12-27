// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

// Serialized SHA-256 for the MODEL_END digest: one SB_RAM40_4K holds K, the
// initial vector, the chaining state H, the eight working variables a..h and
// two 16-word message buffers; one 16-bit adder does every addition as two
// half-word steps.  Bytes enter one at a time; the digest leaves as eight
// 32-bit words, H0 first, each paired with the same-indexed word of the
// host-declared digest, so the MODEL_END comparator compares two streams and
// holds neither.
//
// Memory map (256 x 16, word w occupies {2w: high half, 2w+1: low half}):
//   0..127   K[0..63]        (ROM, initialised from the bitstream)
//   128..143 IV[0..7]        (ROM)
//   144..159 H[0..7]         chaining state
//   160..175 a..h            rotating: variable v of round t sits at slot (v - t) mod 8
//   176..207 buffer 0        message words, then the expanded schedule ring
//   208..239 buffer 1
//   240..255 host digest     the MODEL_BEGIN declaration, written through the host byte port
//
// Every round is a fixed 39-step microprogram (30 when t < 16), so the cycle
// count of a block is data independent: 16*30 + 48*39 + 17 + 56 = 2,425.
// The output sweep takes five steps per word, 40 cycles for the eight.

`default_nettype none

module bitgpt_sha256_serial (
    input  wire         clk,
    input  wire         rst_n,

    // A start pulse discards any digest in progress and begins a new one.
    input  wire         start,

    // Message bytes.  The producer must hold in_valid low while finish is
    // high; finish is a level meaning "no more bytes after those accepted".
    input  wire         in_valid,
    input  wire [7:0]   in_byte,
    output logic        in_ready,
    input  wire         finish,

    // The host-declared digest (MODEL_BEGIN, 32 bytes, H0's most significant
    // byte first) is parked at 240..255 through this port, so the comparator
    // needs neither flops nor SPRAM for it.  Bytes are accepted whenever the
    // write port is free; host_ready stays low after the 32nd byte until the
    // next start.  All 32 must be accepted before the output sweep begins.
    input  wire         host_valid,
    input  wire [7:0]   host_byte,
    output logic        host_ready,

    output logic        busy,
    output logic        digest_valid,
    output logic [31:0] digest_word,
    output logic [31:0] host_word,    // same-indexed host digest word, valid with digest_valid
    output logic        done
);

    // ------------------------------------------------------------------
    // The one memory.
    // ------------------------------------------------------------------
    localparam logic [7:0] K_BASE  = 8'd0;
    localparam logic [7:0] IV_BASE = 8'd128;
    localparam logic [7:0] H_BASE  = 8'd144;
    localparam logic [7:0] V_BASE  = 8'd160;
    localparam logic [7:0] B0_BASE = 8'd176;
    localparam logic [7:0] HOST_BASE = 8'd240;

    (* ram_style = "block", no_rw_check *)
    logic [15:0] mem [0:255];
    `include "bitgpt_sha256_mem_init.vh"

    logic        rd_en;
    logic [7:0]  rd_addr;
    logic [15:0] rd_data;
    logic        wr_en;
    logic [7:0]  wr_addr;
    logic [15:0] wr_data;

    always_ff @(posedge clk) begin
        if (rd_en) rd_data <= mem[rd_addr];
        if (wr_en) mem[wr_addr] <= wr_data;
    end

    // ------------------------------------------------------------------
    // Datapath registers.
    // ------------------------------------------------------------------
    logic [31:0] acc;      // accumulator, added to 16 bits at a time
    logic        cy;       // carry from the low half-add to the high one
    logic [31:0] x_reg;    // staging: e, a, d, W[t-15]
    logic [31:0] y_reg;    // staging: f, b, W[t-2]
    logic [31:0] t1_reg;

    function automatic logic [31:0] rotr(input logic [31:0] v, input int unsigned n);
        rotr = (v >> n) | (v << (32 - n));
    endfunction

    wire [31:0] sig0_x = rotr(x_reg, 7)  ^ rotr(x_reg, 18) ^ (x_reg >> 3);
    wire [31:0] sig1_y = rotr(y_reg, 17) ^ rotr(y_reg, 19) ^ (y_reg >> 10);
    wire [31:0] big1_x = rotr(x_reg, 6)  ^ rotr(x_reg, 11) ^ rotr(x_reg, 25);
    wire [31:0] big0_x = rotr(x_reg, 2)  ^ rotr(x_reg, 13) ^ rotr(x_reg, 22);

    // ------------------------------------------------------------------
    // Arrival actions (what to do with the word read one cycle earlier) and
    // internal operations (adder work that needs no memory word).
    // ------------------------------------------------------------------
    typedef enum logic [3:0] {
        A_NONE, A_ACC_LD_LO, A_ACC_LD_HI, A_ACC_ADD_LO, A_ACC_ADD_HI,
        A_X_LO, A_X_HI, A_Y_LO, A_Y_HI, A_CH_LO, A_CH_HI, A_MAJ_LO, A_MAJ_HI,
        A_PASS, A_DIG_HI
    } act_t;

    typedef enum logic [3:0] {
        O_NONE, O_ADD_S0X_LO, O_ADD_S0X_HI, O_ADD_S1Y_LO, O_ADD_S1Y_HI,
        O_ADD_B1X_LO, O_ADD_B1X_HI, O_LD_B0X_LO, O_LD_B0X_HI,
        O_ADD_T1_LO, O_ADD_T1_HI, O_LD_T1_LO, O_LD_T1_HI,
        O_ADD_X_LO, O_ADD_X_HI, O_T1_LD
    } op_t;

    act_t       pend_act;
    logic [7:0] pend_wr_addr;
    act_t       next_act;
    logic [7:0] next_wr_addr;
    op_t        op_now;

    // ------------------------------------------------------------------
    // Control state.
    // ------------------------------------------------------------------
    typedef enum logic [2:0] {
        S_IDLE, S_INIT, S_WAIT, S_LOAD, S_ROUND, S_HUPD, S_OUT, S_DONE
    } state_t;
    state_t state;

    typedef enum logic [2:0] { P_NONE, P_80, P_ZERO, P_LEN, P_DONE } pad_t;
    pad_t pad;

    logic [5:0] step;     // microprogram step within a round / H update / copy
    logic [5:0] t;        // round counter
    logic [2:0] base;     // rotating variable base: variable v is slot (base + v) & 7
    logic [2:0] widx;     // H word index for the update and the output sweep
    logic [4:0] cnt;      // copy counter

    // Byte path.
    logic [5:0]  byte_idx;   // index of the next byte within the fill buffer
    logic [7:0]  hi_byte;
    logic        fill_sel;
    logic        comp_sel;
    logic [1:0]  pending;
    logic [31:0] msg_bytes;
    logic [2:0]  len_idx;
    logic        finish_seen;

    // Host digest path.
    logic [5:0]  host_idx;   // bytes accepted so far; bit 5 set after the 32nd
    logic [7:0]  host_hi;

    wire accept_ext = (state == S_WAIT || state == S_LOAD ||
                       state == S_ROUND || state == S_HUPD) &&
                      pad == P_NONE && !finish_seen;

    // Padding bytes.
    wire [63:0] bit_length = {29'd0, msg_bytes, 3'd0};
    logic [7:0] pad_byte;
    logic       pad_valid;
    always_comb begin
        pad_byte  = 8'h00;
        pad_valid = 1'b0;
        case (pad)
            P_80:   begin pad_byte = 8'h80; pad_valid = 1'b1; end
            P_ZERO: begin pad_byte = 8'h00; pad_valid = (byte_idx != 6'd56); end
            P_LEN:  begin
                pad_valid = 1'b1;
                case (len_idx)
                    3'd0: pad_byte = bit_length[63:56];
                    3'd1: pad_byte = bit_length[55:48];
                    3'd2: pad_byte = bit_length[47:40];
                    3'd3: pad_byte = bit_length[39:32];
                    3'd4: pad_byte = bit_length[31:24];
                    3'd5: pad_byte = bit_length[23:16];
                    3'd6: pad_byte = bit_length[15:8];
                    default: pad_byte = bit_length[7:0];
                endcase
            end
            default: ;
        endcase
    end

    wire ext_valid = in_valid && accept_ext;
    wire src_valid = pad_valid || ext_valid;
    wire [7:0] src_byte = pad_valid ? pad_byte : in_byte;

    // The compressor owns the write port on the cycles it writes; bytes wait.
    logic comp_wr;
    wire  path_ready = !pending[fill_sel] && !comp_wr;
    wire  byte_take  = src_valid && path_ready;
    assign in_ready  = accept_ext && path_ready && !pad_valid;

    // The host digest takes the write port only when neither the compressor
    // nor the message stream wants it, so it never delays the image.  Nothing
    // is accepted in the start cycle itself: start clears host_idx, and a byte
    // taken alongside it would be counted by neither the old run nor the new.
    wire  msg_wr     = byte_take && byte_idx[0];
    assign host_ready = !host_idx[5] && !comp_wr && !msg_wr && !start;
    wire  host_take  = host_valid && host_ready;

    wire [7:0] fill_base = B0_BASE + {2'b00, fill_sel, 5'b00000};
    wire [7:0] comp_base = B0_BASE + {2'b00, comp_sel, 5'b00000};

    // ------------------------------------------------------------------
    // Microprogram: read issue, arrival action, internal op, write.
    // ------------------------------------------------------------------
    // Address helpers.
    function automatic logic [7:0] w_addr(input logic [7:0] bufbase,
                                          input logic [3:0] round_slot,
                                          input logic [3:0] back,
                                          input logic half);
        logic [3:0] slot;
        slot = round_slot - back;
        w_addr = bufbase + {3'b000, slot, half};
    endfunction

    function automatic logic [7:0] v_addr(input logic [2:0] b, input logic [2:0] v,
                                          input logic half);
        logic [2:0] slot;
        slot = b + v;
        v_addr = V_BASE + {4'b0000, slot, half};
    endfunction

    localparam logic HI = 1'b0;
    localparam logic LO = 1'b1;

    // Step writes within a round.
    logic       round_wr;
    logic [7:0] round_wr_addr;
    logic       round_wr_hi;

    always_comb begin
        rd_en         = 1'b0;
        rd_addr       = 8'd0;
        next_act      = A_NONE;
        next_wr_addr  = 8'd0;
        op_now        = O_NONE;
        round_wr      = 1'b0;
        round_wr_addr = 8'd0;
        round_wr_hi   = 1'b0;

        case (state)
            S_INIT: begin
                if (cnt < 5'd16) begin
                    rd_en        = 1'b1;
                    rd_addr      = IV_BASE + {3'b000, cnt};
                    next_act     = A_PASS;
                    next_wr_addr = H_BASE + {3'b000, cnt};
                end
            end
            S_LOAD: begin
                if (cnt < 5'd16) begin
                    rd_en        = 1'b1;
                    rd_addr      = H_BASE + {3'b000, cnt};
                    next_act     = A_PASS;
                    next_wr_addr = V_BASE + {3'b000, cnt};
                end
            end
            S_ROUND: begin
                case (step)
                    6'd0:  begin rd_en = 1; rd_addr = w_addr(comp_base, t[3:0], 4'd0, LO);  next_act = A_ACC_LD_LO; end
                    6'd1:  begin rd_en = 1; rd_addr = w_addr(comp_base, t[3:0], 4'd0, HI);  next_act = A_ACC_LD_HI; end
                    6'd2:  begin rd_en = 1; rd_addr = w_addr(comp_base, t[3:0], 4'd7, LO);  next_act = A_ACC_ADD_LO; end
                    6'd3:  begin rd_en = 1; rd_addr = w_addr(comp_base, t[3:0], 4'd7, HI);  next_act = A_ACC_ADD_HI; end
                    6'd4:  begin rd_en = 1; rd_addr = w_addr(comp_base, t[3:0], 4'd15, LO); next_act = A_X_LO; end
                    6'd5:  begin rd_en = 1; rd_addr = w_addr(comp_base, t[3:0], 4'd15, HI); next_act = A_X_HI; end
                    6'd6:  begin rd_en = 1; rd_addr = w_addr(comp_base, t[3:0], 4'd2, LO);  next_act = A_Y_LO; end
                    6'd7:  begin rd_en = 1; rd_addr = w_addr(comp_base, t[3:0], 4'd2, HI);  next_act = A_Y_HI; op_now = O_ADD_S0X_LO; end
                    6'd8:  op_now = O_ADD_S0X_HI;
                    6'd9:  op_now = O_ADD_S1Y_LO;
                    6'd10: op_now = O_ADD_S1Y_HI;
                    6'd11: begin rd_en = 1; rd_addr = K_BASE + {1'b0, t, LO}; next_act = A_ACC_ADD_LO;
                                 round_wr = 1; round_wr_addr = w_addr(comp_base, t[3:0], 4'd0, LO); round_wr_hi = 0; end
                    6'd12: begin rd_en = 1; rd_addr = K_BASE + {1'b0, t, HI}; next_act = A_ACC_ADD_HI;
                                 round_wr = 1; round_wr_addr = w_addr(comp_base, t[3:0], 4'd0, HI); round_wr_hi = 1; end
                    6'd13: begin rd_en = 1; rd_addr = v_addr(base, 3'd7, LO); next_act = A_ACC_ADD_LO; end   // h
                    6'd14: begin rd_en = 1; rd_addr = v_addr(base, 3'd7, HI); next_act = A_ACC_ADD_HI; end
                    6'd15: begin rd_en = 1; rd_addr = v_addr(base, 3'd4, LO); next_act = A_X_LO; end        // e
                    6'd16: begin rd_en = 1; rd_addr = v_addr(base, 3'd4, HI); next_act = A_X_HI; end
                    6'd17: begin rd_en = 1; rd_addr = v_addr(base, 3'd5, LO); next_act = A_Y_LO; end        // f
                    6'd18: begin rd_en = 1; rd_addr = v_addr(base, 3'd5, HI); next_act = A_Y_HI; op_now = O_ADD_B1X_LO; end
                    6'd19: op_now = O_ADD_B1X_HI;
                    6'd20: begin rd_en = 1; rd_addr = v_addr(base, 3'd6, LO); next_act = A_CH_LO; end       // g
                    6'd21: begin rd_en = 1; rd_addr = v_addr(base, 3'd6, HI); next_act = A_CH_HI; end
                    6'd22: begin rd_en = 1; rd_addr = v_addr(base, 3'd0, LO); next_act = A_X_LO; end        // a
                    6'd23: begin rd_en = 1; rd_addr = v_addr(base, 3'd0, HI); next_act = A_X_HI; op_now = O_T1_LD; end
                    6'd24: begin rd_en = 1; rd_addr = v_addr(base, 3'd1, LO); next_act = A_Y_LO; end        // b
                    6'd25: begin rd_en = 1; rd_addr = v_addr(base, 3'd1, HI); next_act = A_Y_HI; op_now = O_LD_B0X_LO; end
                    6'd26: op_now = O_LD_B0X_HI;
                    6'd27: begin rd_en = 1; rd_addr = v_addr(base, 3'd2, LO); next_act = A_MAJ_LO; end      // c
                    6'd28: begin rd_en = 1; rd_addr = v_addr(base, 3'd2, HI); next_act = A_MAJ_HI; end
                    6'd29: begin rd_en = 1; rd_addr = v_addr(base, 3'd3, LO); next_act = A_X_LO; end        // d
                    6'd30: begin rd_en = 1; rd_addr = v_addr(base, 3'd3, HI); next_act = A_X_HI; op_now = O_ADD_T1_LO; end
                    6'd31: op_now = O_ADD_T1_HI;
                    6'd32: begin round_wr = 1; round_wr_addr = v_addr(base, 3'd7, LO); round_wr_hi = 0; end  // a' into old h
                    6'd33: begin round_wr = 1; round_wr_addr = v_addr(base, 3'd7, HI); round_wr_hi = 1; op_now = O_LD_T1_LO; end
                    6'd34: op_now = O_LD_T1_HI;
                    6'd35: op_now = O_ADD_X_LO;
                    6'd36: op_now = O_ADD_X_HI;
                    6'd37: begin round_wr = 1; round_wr_addr = v_addr(base, 3'd3, LO); round_wr_hi = 0; end  // e' into old d
                    6'd38: begin round_wr = 1; round_wr_addr = v_addr(base, 3'd3, HI); round_wr_hi = 1; end
                    default: ;
                endcase
            end
            S_HUPD: begin
                case (step)
                    6'd0: begin rd_en = 1; rd_addr = H_BASE + {4'b0000, widx, LO}; next_act = A_ACC_LD_LO; end
                    6'd1: begin rd_en = 1; rd_addr = H_BASE + {4'b0000, widx, HI}; next_act = A_ACC_LD_HI; end
                    6'd2: begin rd_en = 1; rd_addr = v_addr(base, widx, LO);       next_act = A_ACC_ADD_LO; end
                    6'd3: begin rd_en = 1; rd_addr = v_addr(base, widx, HI);       next_act = A_ACC_ADD_HI; end
                    6'd5: begin round_wr = 1; round_wr_addr = H_BASE + {4'b0000, widx, LO}; round_wr_hi = 0; end
                    6'd6: begin round_wr = 1; round_wr_addr = H_BASE + {4'b0000, widx, HI}; round_wr_hi = 1; end
                    default: ;
                endcase
            end
            S_OUT: begin
                // Computed word into x_reg, host word into y_reg / rd_data;
                // A_DIG_HI emits both together.
                case (step)
                    6'd0: begin rd_en = 1; rd_addr = H_BASE + {4'b0000, widx, LO};    next_act = A_X_LO; end
                    6'd1: begin rd_en = 1; rd_addr = H_BASE + {4'b0000, widx, HI};    next_act = A_X_HI; end
                    6'd2: begin rd_en = 1; rd_addr = HOST_BASE + {4'b0000, widx, LO}; next_act = A_Y_LO; end
                    6'd3: begin rd_en = 1; rd_addr = HOST_BASE + {4'b0000, widx, HI}; next_act = A_DIG_HI; end
                    default: ;
                endcase
            end
            default: ;
        endcase
    end

    assign comp_wr = round_wr || (pend_act == A_PASS);

    // Write port arbitration: compressor first, then the byte path.
    always_comb begin
        wr_en   = 1'b0;
        wr_addr = 8'd0;
        wr_data = 16'd0;
        if (pend_act == A_PASS) begin
            wr_en   = 1'b1;
            wr_addr = pend_wr_addr;
            wr_data = rd_data;
        end else if (round_wr) begin
            wr_en   = 1'b1;
            wr_addr = round_wr_addr;
            wr_data = round_wr_hi ? acc[31:16] : acc[15:0];
        end else if (msg_wr) begin
            wr_en   = 1'b1;
            wr_addr = fill_base + {2'b00, byte_idx[5:1]};
            wr_data = {hi_byte, src_byte};
        end else if (host_take && host_idx[0]) begin
            wr_en   = 1'b1;
            wr_addr = HOST_BASE + {4'b0000, host_idx[4:1]};
            wr_data = {host_hi, host_byte};
        end
    end

    // ------------------------------------------------------------------
    // The adder: one 16-bit add per cycle, from an arrival action or an op.
    // ------------------------------------------------------------------
    logic        add_en;
    logic        add_hi;     // which accumulator half receives the result
    logic        add_load;   // load (operand only) rather than accumulate
    logic [15:0] add_opb;

    wire [15:0] x_lo = x_reg[15:0];
    wire [15:0] x_hi = x_reg[31:16];
    wire [15:0] y_lo = y_reg[15:0];
    wire [15:0] y_hi = y_reg[31:16];
    wire [15:0] ch_lo  = (x_lo & y_lo) ^ (~x_lo & rd_data);
    wire [15:0] ch_hi  = (x_hi & y_hi) ^ (~x_hi & rd_data);
    wire [15:0] maj_lo = (x_lo & y_lo) ^ (x_lo & rd_data) ^ (y_lo & rd_data);
    wire [15:0] maj_hi = (x_hi & y_hi) ^ (x_hi & rd_data) ^ (y_hi & rd_data);

    always_comb begin
        add_en   = 1'b0;
        add_hi   = 1'b0;
        add_load = 1'b0;
        add_opb  = 16'd0;
        case (pend_act)
            A_ACC_LD_LO:  begin add_en = 1; add_hi = 0; add_load = 1; add_opb = rd_data; end
            A_ACC_LD_HI:  begin add_en = 1; add_hi = 1; add_load = 1; add_opb = rd_data; end
            A_ACC_ADD_LO: begin add_en = 1; add_hi = 0; add_opb = rd_data; end
            A_ACC_ADD_HI: begin add_en = 1; add_hi = 1; add_opb = rd_data; end
            A_CH_LO:      begin add_en = 1; add_hi = 0; add_opb = ch_lo; end
            A_CH_HI:      begin add_en = 1; add_hi = 1; add_opb = ch_hi; end
            A_MAJ_LO:     begin add_en = 1; add_hi = 0; add_opb = maj_lo; end
            A_MAJ_HI:     begin add_en = 1; add_hi = 1; add_opb = maj_hi; end
            default: ;
        endcase
        case (op_now)
            O_ADD_S0X_LO: begin add_en = 1; add_hi = 0; add_opb = sig0_x[15:0]; end
            O_ADD_S0X_HI: begin add_en = 1; add_hi = 1; add_opb = sig0_x[31:16]; end
            O_ADD_S1Y_LO: begin add_en = 1; add_hi = 0; add_opb = sig1_y[15:0]; end
            O_ADD_S1Y_HI: begin add_en = 1; add_hi = 1; add_opb = sig1_y[31:16]; end
            O_ADD_B1X_LO: begin add_en = 1; add_hi = 0; add_opb = big1_x[15:0]; end
            O_ADD_B1X_HI: begin add_en = 1; add_hi = 1; add_opb = big1_x[31:16]; end
            O_LD_B0X_LO:  begin add_en = 1; add_hi = 0; add_load = 1; add_opb = big0_x[15:0]; end
            O_LD_B0X_HI:  begin add_en = 1; add_hi = 1; add_load = 1; add_opb = big0_x[31:16]; end
            O_ADD_T1_LO:  begin add_en = 1; add_hi = 0; add_opb = t1_reg[15:0]; end
            O_ADD_T1_HI:  begin add_en = 1; add_hi = 1; add_opb = t1_reg[31:16]; end
            O_LD_T1_LO:   begin add_en = 1; add_hi = 0; add_load = 1; add_opb = t1_reg[15:0]; end
            O_LD_T1_HI:   begin add_en = 1; add_hi = 1; add_load = 1; add_opb = t1_reg[31:16]; end
            O_ADD_X_LO:   begin add_en = 1; add_hi = 0; add_opb = x_lo; end
            O_ADD_X_HI:   begin add_en = 1; add_hi = 1; add_opb = x_hi; end
            default: ;
        endcase
    end

    wire [15:0] add_opa = add_load ? 16'd0 : (add_hi ? acc[31:16] : acc[15:0]);
    wire        add_cin = (add_hi && !add_load) ? cy : 1'b0;
    wire [16:0] add_sum = {1'b0, add_opa} + {1'b0, add_opb} + {16'd0, add_cin};

    // ------------------------------------------------------------------
    // Sequential state.
    // ------------------------------------------------------------------
    wire round_t_lt16 = (t < 6'd16);

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state        <= S_IDLE;
            pad          <= P_NONE;
            pend_act     <= A_NONE;
            pend_wr_addr <= 8'd0;
            acc          <= 32'd0;
            cy           <= 1'b0;
            x_reg        <= 32'd0;
            y_reg        <= 32'd0;
            t1_reg       <= 32'd0;
            step         <= 6'd0;
            t            <= 6'd0;
            base         <= 3'd0;
            widx         <= 3'd0;
            cnt          <= 5'd0;
            byte_idx     <= 6'd0;
            hi_byte      <= 8'd0;
            fill_sel     <= 1'b0;
            comp_sel     <= 1'b0;
            pending      <= 2'b00;
            msg_bytes    <= 32'd0;
            len_idx      <= 3'd0;
            finish_seen  <= 1'b0;
            host_idx     <= 6'd0;
            host_hi      <= 8'd0;
            digest_valid <= 1'b0;
            digest_word  <= 32'd0;
            host_word    <= 32'd0;
        end else begin
            digest_valid <= 1'b0;
            pend_act     <= rd_en ? next_act : A_NONE;
            pend_wr_addr <= next_wr_addr;

            // Arrival actions that are not adds.
            case (pend_act)
                A_X_LO:  x_reg[15:0]  <= rd_data;
                A_X_HI:  x_reg[31:16] <= rd_data;
                A_Y_LO:  y_reg[15:0]  <= rd_data;
                A_Y_HI:  y_reg[31:16] <= rd_data;
                A_DIG_HI: begin
                    digest_word  <= x_reg;
                    host_word    <= {rd_data, y_reg[15:0]};
                    digest_valid <= 1'b1;
                end
                default: ;
            endcase

            if (op_now == O_T1_LD) t1_reg <= acc;

            if (add_en) begin
                if (add_hi) acc[31:16] <= add_sum[15:0];
                else begin
                    acc[15:0] <= add_sum[15:0];
                    cy        <= add_sum[16];
                end
            end

            // Byte path.
            if (byte_take) begin
                if (!byte_idx[0]) hi_byte <= src_byte;
                byte_idx <= byte_idx + 6'd1;
                if (byte_idx == 6'd63) begin
                    pending[fill_sel] <= 1'b1;
                    fill_sel          <= ~fill_sel;
                end
                if (ext_valid && !pad_valid) msg_bytes <= msg_bytes + 32'd1;
            end

            // Host digest path.
            if (host_take) begin
                if (!host_idx[0]) host_hi <= host_byte;
                host_idx <= host_idx + 6'd1;
            end

            // Padding sequencer.
            case (pad)
                P_NONE: if (finish && accept_ext && !in_valid) begin
                            finish_seen <= 1'b1;
                            pad         <= P_80;
                        end
                P_80:   if (byte_take) pad <= P_ZERO;
                P_ZERO: if (byte_idx == 6'd56) pad <= P_LEN;
                P_LEN:  if (byte_take) begin
                            len_idx <= len_idx + 3'd1;
                            if (len_idx == 3'd7) pad <= P_DONE;
                        end
                default: ;
            endcase

            // Main sequencer.
            if (start) begin
                state        <= S_INIT;
                cnt          <= 5'd0;
                pend_act     <= A_NONE;
                pad          <= P_NONE;
                finish_seen  <= 1'b0;
                byte_idx     <= 6'd0;
                fill_sel     <= 1'b0;
                comp_sel     <= 1'b0;
                pending      <= 2'b00;
                msg_bytes    <= 32'd0;
                len_idx      <= 3'd0;
                host_idx     <= 6'd0;
                widx         <= 3'd0;
                step         <= 6'd0;
            end else begin
                case (state)
                    S_INIT: begin
                        if (cnt == 5'd16) state <= S_WAIT;
                        cnt <= cnt + 5'd1;
                    end
                    S_WAIT: begin
                        if (pending[comp_sel]) begin
                            state <= S_LOAD;
                            cnt   <= 5'd0;
                        end else if (pad == P_DONE) begin
                            state <= S_OUT;
                            step  <= 6'd0;
                            widx  <= 3'd0;
                        end
                    end
                    S_LOAD: begin
                        if (cnt == 5'd16) begin
                            state <= S_ROUND;
                            step  <= 6'd0;
                            t     <= 6'd0;
                            base  <= 3'd0;
                        end
                        cnt <= cnt + 5'd1;
                    end
                    S_ROUND: begin
                        if (step == 6'd1 && round_t_lt16) step <= 6'd11;
                        else if (step == 6'd38) begin
                            step <= 6'd0;
                            base <= base - 3'd1;
                            t    <= t + 6'd1;
                            if (t == 6'd63) begin
                                state <= S_HUPD;
                                widx  <= 3'd0;
                            end
                        end else step <= step + 6'd1;
                    end
                    S_HUPD: begin
                        if (step == 6'd6) begin
                            step <= 6'd0;
                            widx <= widx + 3'd1;
                            if (widx == 3'd7) begin
                                state             <= S_WAIT;
                                pending[comp_sel] <= 1'b0;
                                comp_sel          <= ~comp_sel;
                            end
                        end else step <= step + 6'd1;
                    end
                    S_OUT: begin
                        if (step == 6'd4) begin
                            step <= 6'd0;
                            widx <= widx + 3'd1;
                            if (widx == 3'd7) state <= S_DONE;
                        end else step <= step + 6'd1;
                    end
                    default: ;
                endcase
            end
        end
    end

    assign busy = (state != S_IDLE) && (state != S_DONE);
    assign done = (state == S_DONE);

endmodule

`default_nettype wire
