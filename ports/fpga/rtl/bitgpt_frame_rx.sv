// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The receive half of the transport: SLIP de-framing, the CRC-16 check and the
// 256-byte RX staging memory behind one interface, so the protocol core above
// sees whole validated frames and never a byte stream.
//
// Unescaped layout, PROTOCOL.md:112:
//
//     TYPE(1) | SEQ(1) | LEN(2, big-endian) | PAYLOAD(LEN) | CRC16(2, BE)
//
// LEN is at most 250, so a well-formed unescaped frame is 6..256 bytes
// (PROTOCOL.md:115-116).  The staging memory holds the frame exactly as it
// arrives, header and CRC included, at addresses 0..255; the payload read port
// therefore reads address pay_addr + 4 and pay_addr is a payload index, not a
// frame offset.  pay_data is a registered read: present pay_addr, take
// pay_data on the following cycle.  The reader must keep pay_addr below
// frame_len; nothing above that index belongs to the payload.
//
// DISCARD POLICY -- PROTOCOL.md:1181-1190, quoted in full because every one of
// the seven cases is implemented here and none of them produces frame_valid:
//
//     The receiver discards, with no reply, on:
//     :1183  CRC mismatch;
//     :1184  a frame truncated by an early END;
//     :1185  LEN inconsistent with the bytes actually received before END;
//     :1186  LEN above 250;
//     :1187  an ESC followed by any byte other than ESC_END or ESC_ESC;
//     :1188  more than 256 unescaped bytes before an END, discarding until the
//            next END;
//     :1190  an empty frame.
//
// LEN AND CRC ARE DISCARDS, NOT DELIVERIES.  :1185 and :1186 name the two LEN
// failures in the same discard list as the CRC mismatch, so a frame whose LEN
// exceeds 250 or disagrees with its own byte count is dropped here and never
// reaches the core.  That does not conflict with the ERR_BAD_LENGTH reply of
// PROTOCOL.md:1103: that error is about a LEN that is wrong *for its TYPE*
// against the fixed table of PROTOCOL.md:1510-1518, which is a well-framed
// frame the core answers, and it is decided above this module.  Consequently
// frame_len_ok and frame_crc_ok are both 1 whenever frame_valid is 1.  They
// are driven from the real conditions and exported anyway, as redundant
// assertions the core and the testbench can check, and as the hook if the
// policy is ever revisited; they are the same kind of retained redundancy as
// check 2 of bitgpt_model_end_check.
//
// UNCONSUMED-FRAME POLICY.  frame_valid is a level held until frame_consume.
// The protocol is stop and wait (PROTOCOL.md:914-919): the host keeps at most
// one command outstanding, and that is exactly what bounds this single-frame
// buffer (:923-926).  A frame that arrives while a previous one is still
// unconsumed is therefore a host that broke the rule or line noise, and it is
// DISCARDED: the staging memory is not written while frame_valid is high, so
// the frame the core is reading can never be corrupted underneath it, and any
// frame that had even one byte arrive during that window is dropped whole.
// Each such drop increments dropped_frames.
//
// dropped_frames is an 8-bit saturating count of every non-empty frame the
// receiver threw away -- the malformed ones above and the stop-and-wait
// collisions alike.  Empty frames are not errors and are not counted.  It has
// no effect on the datapath; it exists for a debug path in the core.
module bitgpt_frame_rx (
    input  wire         clk,
    input  wire         rst_n,

    input  wire         in_valid,        // one byte off the UART
    input  wire [7:0]   in_byte,

    output logic        frame_valid,     // level, held until frame_consume
    output logic [7:0]  frame_type,
    output logic [7:0]  frame_seq,
    output logic [15:0] frame_len,       // the LEN field as received
    output logic        frame_len_ok,    // LEN <= 250 and byte count == LEN + 6
    output logic        frame_crc_ok,
    input  wire         frame_consume,   // one cycle: releases the buffer

    input  wire [7:0]   pay_addr,        // payload index, registered read
    output logic [7:0]  pay_data,

    output logic [7:0]  dropped_frames
);

    // ------------------------------------------------------------------
    // SLIP de-framing.
    // ------------------------------------------------------------------
    wire       out_valid;
    wire [7:0] out_byte;
    wire       frame_end;
    wire       frame_abort;

    bitgpt_slip_rx slip (
        .clk(clk),
        .rst_n(rst_n),
        .in_valid(in_valid),
        .in_byte(in_byte),
        .out_valid(out_valid),
        .out_byte(out_byte),
        .frame_end(frame_end),
        .frame_abort(frame_abort)
    );

    wire boundary = frame_end || frame_abort;

    // ------------------------------------------------------------------
    // CRC over every unescaped byte including the two CRC bytes: the
    // generator has no final XOR, so a good frame leaves 0x0000.
    // ------------------------------------------------------------------
    wire [15:0] crc;

    bitgpt_crc16 crc_unit (
        .clk(clk),
        .rst_n(rst_n),
        .clear(boundary),
        .byte_valid(out_valid),
        .byte_in(out_byte),
        .crc(crc)
    );

    // ------------------------------------------------------------------
    // Byte counter, header capture and the collision flag.  ucnt saturates at
    // 257: any value above 256 is "more than 256 unescaped bytes".
    // ------------------------------------------------------------------
    logic [8:0]  ucnt;
    logic [7:0]  cap_type;
    logic [7:0]  cap_seq;
    logic [15:0] cap_len;
    logic        collide;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            ucnt     <= 9'd0;
            cap_type <= 8'd0;
            cap_seq  <= 8'd0;
            cap_len  <= 16'd0;
            collide  <= 1'b0;
        end else if (boundary) begin
            ucnt    <= 9'd0;
            collide <= 1'b0;
        end else if (out_valid) begin
            if (ucnt != 9'd257)
                ucnt <= ucnt + 9'd1;
            if (frame_valid)
                collide <= 1'b1;
            case (ucnt)
                9'd0: cap_type       <= out_byte;
                9'd1: cap_seq        <= out_byte;
                9'd2: cap_len[15:8]  <= out_byte;
                9'd3: cap_len[7:0]   <= out_byte;
                default: ;
            endcase
        end
    end

    // ------------------------------------------------------------------
    // 256-byte staging memory: one write port off the stream, one registered
    // read port for the core.  Inferred block RAM, one DP16KD.
    // ------------------------------------------------------------------
    wire       mem_we   = out_valid && !ucnt[8] && !frame_valid;
    wire [7:0] mem_wa   = ucnt[7:0];
    wire [7:0] mem_ra   = pay_addr + 8'd4;

    (* ram_style = "block", no_rw_check *)
    logic [7:0] stage [0:255];

    always_ff @(posedge clk) begin
        if (mem_we)
            stage[mem_wa] <= out_byte;
        pay_data <= stage[mem_ra];
    end

    // ------------------------------------------------------------------
    // Acceptance.  size_ok is implied by len_ok and is kept separate so the
    // two size discards of :1184 and :1188 stay legible; synthesis folds it.
    // ------------------------------------------------------------------
    wire [15:0] ucnt_ext = {7'd0, ucnt};
    wire        size_ok  = (ucnt >= 9'd6) && (ucnt <= 9'd256);
    wire        len_ok   = (cap_len <= 16'd250) && (ucnt_ext == (cap_len + 16'd6));
    wire        crc_ok   = (crc == 16'h0000);
    wire        accept   = frame_end && !collide && size_ok && len_ok && crc_ok;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            frame_valid    <= 1'b0;
            frame_type     <= 8'd0;
            frame_seq      <= 8'd0;
            frame_len      <= 16'd0;
            frame_len_ok   <= 1'b0;
            frame_crc_ok   <= 1'b0;
            dropped_frames <= 8'd0;
        end else begin
            if (accept) begin
                frame_valid  <= 1'b1;
                frame_type   <= cap_type;
                frame_seq    <= cap_seq;
                frame_len    <= cap_len;
                frame_len_ok <= len_ok;
                frame_crc_ok <= crc_ok;
            end else if (frame_consume) begin
                frame_valid  <= 1'b0;
            end
            if ((frame_abort || (frame_end && !accept)) && (dropped_frames != 8'hff))
                dropped_frames <= dropped_frames + 8'd1;
        end
    end

endmodule

`default_nettype wire
