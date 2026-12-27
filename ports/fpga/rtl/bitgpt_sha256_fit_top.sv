// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Place-and-route harness for the serialized SHA-256, on the same pins as the
// F2 fit top so the pinned iCEBreaker PCF applies unchanged.  A 16-bit LFSR,
// stirred by uart_rx so it cannot fold to a constant, supplies 27,312 bytes
// (the pinned image length); the eight digest words leave serially on uart_tx
// so nothing in the core is optimised away.  The harness is a stimulus
// generator, and its own cost (about 80 LUT4 and 73 flops of the 924 and 341
// synthesized together) is not the core's.  Development harness only; the
// gated probe is bitgpt_model_end_fit_top.
module bitgpt_sha256_fit_top (
    input  wire clk_12mhz,
    input  wire reset_n,
    input  wire uart_rx,
    output wire uart_tx,
    output wire led_red_n,
    output wire led_green_n
);

    wire rst_n;
    reset_synchronizer reset_sync (
        .clk(clk_12mhz),
        .reset_n_async(reset_n),
        .reset_n_sync(rst_n)
    );

    logic        start;
    logic [15:0] lfsr;
    logic [14:0] fed;
    logic        finish;
    wire         in_ready;
    wire         digest_valid;
    wire [31:0]  digest_word;
    wire         busy;
    wire         done;
    wire         host_ready;
    wire [31:0]  host_word;
    wire         in_valid = !finish && (fed != 15'd27312);

    always_ff @(posedge clk_12mhz or negedge rst_n) begin
        if (!rst_n) begin
            start  <= 1'b1;
            lfsr   <= 16'hACE1;
            fed    <= 15'd0;
            finish <= 1'b0;
        end else begin
            start <= 1'b0;
            if (in_valid && in_ready) begin
                lfsr <= {lfsr[14:0],
                         lfsr[15] ^ lfsr[13] ^ lfsr[12] ^ lfsr[10] ^ uart_rx};
                fed  <= fed + 15'd1;
            end
            if (fed == 15'd27312)
                finish <= 1'b1;
        end
    end

    bitgpt_sha256_serial core (
        .clk(clk_12mhz),
        .rst_n(rst_n),
        .start(start),
        .in_valid(in_valid),
        .in_byte(lfsr[7:0]),
        .in_ready(in_ready),
        .finish(finish),
        .host_valid(1'b0),
        .host_byte(8'd0),
        .host_ready(host_ready),
        .busy(busy),
        .digest_valid(digest_valid),
        .digest_word(digest_word),
        .host_word(host_word),
        .done(done)
    );

    wire unused_ok = &{1'b0, host_ready, host_word};

    // Serialise each digest word, one bit per cycle.
    logic [31:0] shift;
    logic [5:0]  nbits;
    always_ff @(posedge clk_12mhz or negedge rst_n) begin
        if (!rst_n) begin
            shift <= 32'd0;
            nbits <= 6'd0;
        end else if (digest_valid) begin
            shift <= digest_word;
            nbits <= 6'd32;
        end else if (nbits != 6'd0) begin
            shift <= {shift[30:0], 1'b0};
            nbits <= nbits - 6'd1;
        end
    end

    assign uart_tx     = shift[31];
    assign led_red_n   = ~busy;
    assign led_green_n = ~done;

endmodule

`default_nettype wire
