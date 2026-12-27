// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The transmit half of the transport: the 128-byte TX staging memory, the
// CRC-16 generator and SLIP escaping behind one interface, so the protocol
// core above writes a payload and names a reply, and this module puts the
// frame of PROTOCOL.md:112 on the wire:
//
//     TYPE(1) | SEQ(1) | LEN(2, big-endian) | PAYLOAD(LEN) | CRC16(2, BE)
//
// escaped by bitgpt_slip_tx and closed by a trailing END.  The staging memory
// holds the payload only, unescaped; the header, the CRC and every escape
// expansion are generated as the bytes go past, so no expanded copy is ever
// stored and the buffer stays the 128 bytes MEMORY.md prices.
//
//   wr_en/wr_addr/wr_data   fill the payload, one byte per cycle, any order.
//                           Do not write while busy: the send in flight is
//                           reading the same memory and would take the new
//                           byte.
//   send                    starts a frame with send_type, send_seq and
//                           send_len.  send while busy is IGNORED -- silently,
//                           with no error output -- because the protocol is
//                           stop and wait (PROTOCOL.md:914-919) and a frame
//                           that has begun serialization always finishes
//                           (:937-939); the core must wait for busy to fall.
//   send_len                payload bytes, contract 0..122: 6 header and CRC
//                           bytes plus 122 payload bytes is the 128-byte TX
//                           staging budget, and the largest reply the
//                           protocol defines is HELLO_ACK at 64.  The module
//                           does not police it; the memory physically holds
//                           128 and an index above 127 wraps.
//   busy                    high from the cycle after an accepted send until
//                           the cycle after the trailing END has finished
//                           shifting out of the UART, which is bitgpt_slip_tx
//                           reporting tx_ready high again after the END, not
//                           merely the UART accepting it.
//   tx_valid/tx_data/tx_ready   the byte port of bitgpt_uart_tx.
//
// The LEN field is emitted as a 16-bit big-endian value whose high byte is
// always zero; send_len is the low byte.
module bitgpt_frame_tx (
    input  wire        clk,
    input  wire        rst_n,

    input  wire        wr_en,
    input  wire [6:0]  wr_addr,
    input  wire [7:0]  wr_data,

    input  wire        send,
    input  wire [7:0]  send_type,
    input  wire [7:0]  send_seq,
    input  wire [7:0]  send_len,
    output wire        busy,

    output wire        tx_valid,
    output wire [7:0]  tx_data,
    input  wire        tx_ready
);

    typedef enum logic [3:0] {
        F_IDLE, F_TYPE, F_SEQ, F_LENH, F_LENL, F_FETCH, F_PAY,
        F_CRCH, F_CRCL, F_FLUSH
    } fstate_t;
    fstate_t    state;
    logic [7:0] r_type;
    logic [7:0] r_seq;
    logic [7:0] r_len;
    logic [7:0] idx;

    assign busy = (state != F_IDLE);

    // ------------------------------------------------------------------
    // 128-byte staging memory: one write port for the core, one registered
    // read port for the serializer.  Inferred block RAM, one DP16KD.
    // ------------------------------------------------------------------
    (* ram_style = "block", no_rw_check *)
    logic [7:0] stage [0:127];
    logic [7:0] ram_q;

    always_ff @(posedge clk) begin
        if (wr_en)
            stage[wr_addr] <= wr_data;
        ram_q <= stage[idx[6:0]];
    end

    // ------------------------------------------------------------------
    // The unescaped byte stream into bitgpt_slip_tx.
    // ------------------------------------------------------------------
    logic       slip_valid;
    logic [7:0] slip_byte;
    logic       slip_last;
    wire        slip_ready;
    wire        slip_done;
    wire [15:0] crc;

    always_comb begin
        slip_valid = 1'b0;
        slip_byte  = 8'd0;
        slip_last  = 1'b0;
        case (state)
            F_TYPE: begin slip_valid = 1'b1; slip_byte = r_type;    end
            F_SEQ:  begin slip_valid = 1'b1; slip_byte = r_seq;     end
            F_LENH: begin slip_valid = 1'b1; slip_byte = 8'h00;     end
            F_LENL: begin slip_valid = 1'b1; slip_byte = r_len;     end
            F_PAY:  begin slip_valid = 1'b1; slip_byte = ram_q;     end
            F_CRCH: begin slip_valid = 1'b1; slip_byte = crc[15:8]; end
            F_CRCL: begin slip_valid = 1'b1; slip_byte = crc[7:0]; slip_last = 1'b1; end
            default: begin slip_valid = 1'b0; slip_byte = 8'd0;     end
        endcase
    end

    wire take     = slip_valid && slip_ready;
    wire crc_feed = take && (state != F_CRCH) && (state != F_CRCL);

    bitgpt_crc16 crc_unit (
        .clk(clk),
        .rst_n(rst_n),
        .clear(state == F_IDLE),
        .byte_valid(crc_feed),
        .byte_in(slip_byte),
        .crc(crc)
    );

    bitgpt_slip_tx slip (
        .clk(clk),
        .rst_n(rst_n),
        .in_valid(slip_valid),
        .in_byte(slip_byte),
        .in_last(slip_last),
        .in_ready(slip_ready),
        .tx_valid(tx_valid),
        .tx_data(tx_data),
        .tx_ready(tx_ready),
        .frame_done(slip_done)
    );

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state  <= F_IDLE;
            r_type <= 8'd0;
            r_seq  <= 8'd0;
            r_len  <= 8'd0;
            idx    <= 8'd0;
        end else begin
            case (state)
                F_IDLE: begin
                    if (send) begin
                        r_type <= send_type;
                        r_seq  <= send_seq;
                        r_len  <= send_len;
                        idx    <= 8'd0;
                        state  <= F_TYPE;
                    end
                end
                F_TYPE: if (take) state <= F_SEQ;
                F_SEQ:  if (take) state <= F_LENH;
                F_LENH: if (take) state <= F_LENL;
                F_LENL: if (take) state <= (r_len == 8'd0) ? F_CRCH : F_FETCH;
                F_FETCH: state <= F_PAY;            // one cycle for the registered read
                F_PAY: begin
                    if (take) begin
                        idx <= idx + 8'd1;
                        state <= (idx == (r_len - 8'd1)) ? F_CRCH : F_FETCH;
                    end
                end
                F_CRCH: if (take) state <= F_CRCL;
                F_CRCL: if (take) state <= F_FLUSH;
                F_FLUSH: if (slip_done) state <= F_IDLE;
                default: state <= F_IDLE;
            endcase
        end
    end

endmodule

`default_nettype wire
