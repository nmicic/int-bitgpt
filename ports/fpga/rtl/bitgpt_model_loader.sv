// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The model load path of PROTOCOL.md:958-1056, between the frame receiver's
// payload memory and two consumers that must both see every image byte:
//
//   * bitgpt_model_end_path, which digests the stream, lifts the fingerprint
//     field and runs the five MODEL_END checks.  Its 36-byte header is exactly
//     the MODEL_BEGIN payload -- image length (4, big-endian) then the
//     host-declared SHA-256 (32) -- so MODEL_BEGIN is forwarded verbatim.
//   * the footprint memory, through the sequencer's debug port.
//
// IMAGE BYTES TO FOOTPRINT WORDS.  The packed image is a 448-byte header
// followed by 3,358 64-bit little-endian footprint words (IMAGE.md,
// ports/fpga/tools/pack_model.c), and 448 + 3358 * 8 = 27,312 is the pinned
// length.  Image byte 448 + 8w + i is bits [8i+7:8i] of footprint word w, so
// the engine's own view of the image is words 0..3357 exactly as F5 loads it.
//
// The 448 header bytes are stored too, at words 4702..4757, because
// PROTOCOL.md:1255-1258 requires a repeated MODEL_CHUNK to be answered by
// reading back "the `LEN - 4` bytes resident at that offset in image memory"
// and a retransmission may land anywhere in the image, header included.
// bitgpt_ebr64 is instantiated at 5,120 words; engine_tb.cpp:36 pins the
// engine's own geography as ending at word 4702 (the K/V ring area is
// 3358..4701), so 4702..4757 is free space inside the block RAM the device
// already spends and the header costs no new memory.  448 is a multiple of
// eight, so both regions are word aligned and the lane of image byte i is
// i[2:0] in either of them.
//
// DEBUG PORT HANDSHAKE.  bitgpt_engine.sv:496-500 accepts a debug access in
// the cycle dbg_ready is high and pulses dbg_done one cycle later; the write
// mask is tied to 8'hFF inside the engine, so a whole word is written and this
// module never presents a byte lane mask of its own.  A chunk's ACK is
// withheld until the last word it completed has been acknowledged, so the
// device never reports progress the memory has not taken.
//
// The payload read port is registered: present pay_addr for a cycle, take
// pay_data in the next (bitgpt_frame_rx.sv:17-20).  pay_sel is high whenever
// this module owns that port, so the core's own prefetch and this one never
// drive the same address.
module bitgpt_model_loader (
    input  wire         clk,
    input  wire         rst_n,

    // payload read port of bitgpt_frame_rx, muxed above
    output logic [7:0]  pay_addr,
    input  wire [7:0]   pay_data,
    output wire         pay_sel,

    // one-cycle commands from the protocol core
    input  wire         start_begin,   // stream payload bytes 0..35 as the header
    input  wire         start_chunk,   // append payload bytes 4..4+chunk_len-1
    input  wire         start_verify,  // compare them against the image instead
    input  wire         start_end,     // MODEL_END
    input  wire         discard,       // drop the model and the digest
    input  wire [7:0]   chunk_len,     // 1..246
    input  wire [31:0]  verify_offset,

    output wire         busy,
    output wire         done,          // one cycle when the command has finished
    output logic        match,         // the verify comparison held
    output logic        verdict_pass,
    output logic [3:0]  verdict_flags,
    output logic [31:0] bytes_received,

    // sequencer debug port
    output logic        dbg_valid,
    input  wire         dbg_ready,
    output wire         dbg_write,
    output wire  [2:0]  dbg_space,
    output logic [13:0] dbg_address,
    output logic [63:0] dbg_wdata,
    input  wire         dbg_done,
    input  wire [63:0]  dbg_rdata
);

    localparam [31:0] HEADER_BYTES = 32'd448;
    localparam [13:0] HDR_BASE = 14'd4702;
    localparam [2:0]  SPACE_FOOTPRINT = 3'd0;

    typedef enum logic [3:0] {
        L_IDLE, L_ABORT, L_HDR_ADDR, L_HDR_PUSH,
        L_CHK_ADDR, L_CHK_PUSH, L_WR_REQ, L_WR_ACK,
        L_VER_ADDR, L_VER_CMP, L_RD_REQ, L_RD_ACK,
        L_END_PULSE, L_END_WAIT, L_DONE
    } lstate_t;
    lstate_t lstate;

    logic [7:0]  cnt;        // bytes streamed so far in this command
    logic [7:0]  len;        // bytes this command must stream
    logic        hdr_cmd;    // the command in flight is MODEL_BEGIN
    logic [63:0] word_acc;   // the footprint word being assembled
    logic        last_byte;  // the byte just accepted was the command's last
    logic [31:0] v_base;     // the repeated chunk's declared offset
    logic [63:0] rd_word;    // the image word most recently read back
    logic [13:0] rd_widx;
    logic        rd_valid;

    assign busy    = (lstate != L_IDLE);
    assign done    = (lstate == L_DONE);
    assign pay_sel = busy;

    assign dbg_write = (lstate != L_RD_REQ);
    assign dbg_space = SPACE_FOOTPRINT;

    // ------------------------------------------------------------------
    // The digest and check path.  abort_run is pulsed alone, never in the
    // same cycle as a byte: bitgpt_model_end_path.sv:106-109 resets the
    // header index under abort_run while its SHA-256 host port still sees a
    // byte offered in that cycle, so the two must not overlap.
    // ------------------------------------------------------------------
    logic        mep_byte_valid;
    wire         mep_byte_ready;
    logic        mep_end_pulse;
    logic        mep_abort;
    wire         mep_verdict_valid;
    wire         mep_verdict_pass;
    wire [3:0]   mep_verdict_flags;
    wire         mep_idle;
    wire         mep_in_header;
    wire         mep_loading;
    wire         mep_finishing;
    wire [31:0]  mep_declared_length;
    wire [31:0]  mep_received_length;
    wire         mep_digest_valid;
    wire [31:0]  mep_digest_word;

    bitgpt_model_end_path path (
        .clk(clk),
        .rst_n(rst_n),
        .byte_valid(mep_byte_valid),
        .byte_data(pay_data),
        .byte_ready(mep_byte_ready),
        .end_pulse(mep_end_pulse),
        .abort_run(mep_abort),
        .idle(mep_idle),
        .in_header(mep_in_header),
        .loading(mep_loading),
        .finishing(mep_finishing),
        .declared_length(mep_declared_length),
        .received_length(mep_received_length),
        .digest_valid(mep_digest_valid),
        .digest_word(mep_digest_word),
        .verdict_valid(mep_verdict_valid),
        .verdict_pass(mep_verdict_pass),
        .verdict_flags(mep_verdict_flags)
    );

    // Where the byte now being appended lands, and where the byte now being
    // compared lives.  Both use the same map; 448 is a multiple of eight, so
    // the lane is the low three bits of the image offset in either region.
    wire [31:0] w_rel  = bytes_received - HEADER_BYTES;
    wire        w_img  = (bytes_received >= HEADER_BYTES);
    wire [2:0]  w_lane = bytes_received[2:0];
    wire [13:0] w_widx = w_img ? w_rel[16:3] : (HDR_BASE + {8'd0, bytes_received[8:3]});

    wire [31:0] v_abs  = v_base + {24'd0, cnt};
    wire [31:0] v_rel  = v_abs - HEADER_BYTES;
    wire        v_img  = (v_abs >= HEADER_BYTES);
    wire [2:0]  v_lane = v_abs[2:0];
    wire [13:0] v_widx = v_img ? v_rel[16:3] : (HDR_BASE + {8'd0, v_abs[8:3]});
    wire        v_hit  = rd_valid && (rd_widx == v_widx);
    wire [7:0]  v_byte = rd_word[{v_lane, 3'd0} +: 8];

    // The word this byte completes.  A word is committed either when its last
    // lane arrives or when the chunk ends part way through it: every byte
    // below bytes_received must be resident before the ACK, because the next
    // frame may be a repeat that reads it back.  The lanes above
    // bytes_received in a partial word hold leftovers, but they are never
    // readable -- the core's bound test keeps a repeat inside the received
    // prefix -- and the word is rewritten in full when the load continues,
    // because word_acc keeps the lanes already filled.
    logic [63:0] word_next;
    always_comb begin
        word_next = word_acc;
        word_next[{w_lane, 3'd0} +: 8] = pay_data;
    end
    wire word_flush = (w_lane == 3'd7) || (cnt == len - 8'd1);

    always_comb begin
        mep_byte_valid = 1'b0;
        mep_end_pulse  = 1'b0;
        mep_abort      = 1'b0;
        dbg_valid      = 1'b0;
        case (lstate)
            L_ABORT:     mep_abort      = 1'b1;
            L_HDR_PUSH:  mep_byte_valid = 1'b1;
            L_CHK_PUSH:  mep_byte_valid = 1'b1;
            L_WR_REQ:    dbg_valid      = 1'b1;
            L_RD_REQ:    dbg_valid      = 1'b1;
            L_END_PULSE: mep_end_pulse  = 1'b1;
            default: ;
        endcase
    end

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            lstate         <= L_IDLE;
            pay_addr       <= 8'd0;
            cnt            <= 8'd0;
            len            <= 8'd0;
            hdr_cmd        <= 1'b0;
            word_acc       <= 64'd0;
            last_byte      <= 1'b0;
            bytes_received <= 32'd0;
            v_base         <= 32'd0;
            rd_word        <= 64'd0;
            rd_widx        <= 14'd0;
            rd_valid       <= 1'b0;
            match          <= 1'b0;
            dbg_address    <= 14'd0;
            dbg_wdata      <= 64'd0;
            verdict_pass   <= 1'b0;
            verdict_flags  <= 4'd0;
        end else if (discard) begin
            lstate         <= L_ABORT;
            bytes_received <= 32'd0;
            word_acc       <= 64'd0;
            cnt            <= 8'd0;
            len            <= 8'd0;
            hdr_cmd        <= 1'b0;
            last_byte      <= 1'b0;
            rd_valid       <= 1'b0;
        end else begin
            case (lstate)
                L_IDLE: begin
                    if (start_begin) begin
                        bytes_received <= 32'd0;
                        word_acc       <= 64'd0;
                        cnt            <= 8'd0;
                        len            <= 8'd36;
                        hdr_cmd        <= 1'b1;
                        last_byte      <= 1'b0;
                        rd_valid       <= 1'b0;
                        lstate         <= L_ABORT;
                    end else if (start_chunk) begin
                        cnt       <= 8'd0;
                        len       <= chunk_len;
                        last_byte <= 1'b0;
                        pay_addr  <= 8'd4;
                        lstate    <= L_CHK_ADDR;
                    end else if (start_verify) begin
                        cnt      <= 8'd0;
                        len      <= chunk_len;
                        v_base   <= verify_offset;
                        match    <= 1'b1;
                        pay_addr <= 8'd4;
                        lstate   <= L_VER_ADDR;
                    end else if (start_end) begin
                        lstate <= L_END_PULSE;
                    end
                end

                // One cycle with abort_run high and no byte offered.  It is
                // also the discard path's landing state, from which an idle
                // loader returns straight to L_IDLE.
                L_ABORT: begin
                    if (hdr_cmd) begin
                        pay_addr <= 8'd0;
                        lstate   <= L_HDR_ADDR;
                    end else begin
                        lstate <= L_IDLE;
                    end
                end

                // ---------------- MODEL_BEGIN: the 36-byte header ---------
                L_HDR_ADDR: lstate <= L_HDR_PUSH;
                L_HDR_PUSH: begin
                    if (mep_byte_ready) begin
                        if (cnt == len - 8'd1) begin
                            hdr_cmd <= 1'b0;
                            lstate  <= L_DONE;
                        end else begin
                            cnt      <= cnt + 8'd1;
                            pay_addr <= pay_addr + 8'd1;
                            lstate   <= L_HDR_ADDR;
                        end
                    end
                end

                // ---------------- MODEL_CHUNK: image bytes ----------------
                L_CHK_ADDR: lstate <= L_CHK_PUSH;
                L_CHK_PUSH: begin
                    if (mep_byte_ready) begin
                        bytes_received <= bytes_received + 32'd1;
                        last_byte      <= (cnt == len - 8'd1);
                        word_acc       <= word_next;
                        if (cnt != len - 8'd1) begin
                            cnt      <= cnt + 8'd1;
                            pay_addr <= pay_addr + 8'd1;
                        end
                        if (word_flush) begin
                            dbg_wdata   <= word_next;
                            dbg_address <= w_widx;
                            rd_valid    <= 1'b0;
                            lstate      <= L_WR_REQ;
                        end else begin
                            lstate <= L_CHK_ADDR;
                        end
                    end
                end

                L_WR_REQ: begin
                    if (dbg_ready)
                        lstate <= L_WR_ACK;
                end
                L_WR_ACK: begin
                    if (dbg_done)
                        lstate <= last_byte ? L_DONE : L_CHK_ADDR;
                end

                // ---------------- MODEL_CHUNK: a repeat -------------------
                // PROTOCOL.md:1255-1258.  The bound test that makes this read
                // safe is the core's, above; here the bytes are simply read
                // back a word at a time and compared.  Nothing is absorbed:
                // neither the digest nor bytes_received moves.
                L_VER_ADDR: lstate <= L_VER_CMP;
                L_VER_CMP: begin
                    if (!v_hit) begin
                        dbg_address <= v_widx;
                        lstate      <= L_RD_REQ;
                    end else if (v_byte != pay_data) begin
                        match  <= 1'b0;
                        lstate <= L_DONE;
                    end else if (cnt == len - 8'd1) begin
                        lstate <= L_DONE;
                    end else begin
                        cnt      <= cnt + 8'd1;
                        pay_addr <= pay_addr + 8'd1;
                        lstate   <= L_VER_ADDR;
                    end
                end
                L_RD_REQ: begin
                    if (dbg_ready)
                        lstate <= L_RD_ACK;
                end
                L_RD_ACK: begin
                    if (dbg_done) begin
                        rd_word  <= dbg_rdata;
                        rd_widx  <= dbg_address;
                        rd_valid <= 1'b1;
                        lstate   <= L_VER_CMP;
                    end
                end

                // ---------------- MODEL_END -------------------------------
                L_END_PULSE: lstate <= L_END_WAIT;
                L_END_WAIT: begin
                    if (mep_verdict_valid) begin
                        verdict_pass  <= mep_verdict_pass;
                        verdict_flags <= mep_verdict_flags;
                        lstate        <= L_DONE;
                    end
                end

                L_DONE: lstate <= L_IDLE;
                default: lstate <= L_IDLE;
            endcase
        end
    end

    wire unused_ok = &{1'b0, mep_idle, mep_in_header, mep_loading, mep_finishing,
                       mep_declared_length, mep_received_length, mep_digest_valid,
                       mep_digest_word, w_rel[31:17], v_rel[31:17], v_abs[31:9]};

endmodule

`default_nettype wire
