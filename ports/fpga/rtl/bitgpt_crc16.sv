// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// CRC-16/CCITT-FALSE, one byte per cycle: polynomial 0x1021, initial value
// 0xFFFF, no input or output reflection and no final XOR -- the parameters
// PROTOCOL.md:117-119 fixes for the frame checksum, computed over
// TYPE | SEQ | LEN | PAYLOAD before escaping.
//
//   clear       returns crc to 0xFFFF and wins over byte_valid on the same
//               cycle, so a frame is opened with one clear pulse and then fed
//               byte by byte.
//   byte_valid  consumes byte_in on this edge; crc carries the new value from
//               the next cycle.  There is no backpressure and no ready.
//
// Known answers: the empty message is 0xFFFF, the nine ASCII bytes
// "123456789" are 0x29B1.  Because there is no final XOR and no reflection,
// feeding a message and then its own two CRC bytes most-significant first
// leaves 0x0000.  bitgpt_frame_rx uses that residue instead of holding the
// last two bytes of a frame back in a delay line.
module bitgpt_crc16 (
    input  wire         clk,
    input  wire         rst_n,
    input  wire         clear,
    input  wire         byte_valid,
    input  wire [7:0]   byte_in,
    output logic [15:0] crc
);

    function automatic logic [15:0] crc_step(input logic [15:0] state, input logic [7:0] data);
        logic [15:0] v;
        integer      i;
        begin
            v = state ^ {data, 8'h00};
            for (i = 0; i < 8; i = i + 1)
                v = v[15] ? ({v[14:0], 1'b0} ^ 16'h1021) : {v[14:0], 1'b0};
            crc_step = v;
        end
    endfunction

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n)
            crc <= 16'hffff;
        else if (clear)
            crc <= 16'hffff;
        else if (byte_valid)
            crc <= crc_step(crc, byte_in);
    end

endmodule

`default_nettype wire
