// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

// Streaming MODEL_END comparator: PROTOCOL.md's five checks without a 256-bit
// comparator.  Pinned by the F2 gate's MODEL_END arm (block model_end_check).
//
// PROTOCOL.md:1008-1016 lists five checks. The expensive-looking ones are 4
// and 5, both 256-bit equalities. This probe implements all five WITHOUT ever
// materialising a 256-bit comparator, by exploiting two facts:
//
//   * SHA-256 finalisation produces the digest as H0..H7, eight 32-bit words
//     in sequence, so the comparison can be 32 bits wide and sticky.
//   * The device-pinned digest is a CONSTANT. Selecting word i of a 256-bit
//     constant is not a mux tree: every output bit is a function of the three
//     index bits alone, so it costs at most 32 LUT4 total.
//
// The host-declared digest (MODEL_BEGIN, 32 bytes) is NOT held in flops here.
// bitgpt_sha256_serial parks it in its EBR spare region 240..255 through its
// host byte port and emits it word by word alongside the computed digest;
// host_word is that stream, valid on the same cycles as computed_valid.

`default_nettype none
`include "bitgpt_image_identity.vh"

module bitgpt_model_end_check (
    input  wire        clk,
    input  wire        rst_n,

    // Check 1/2 inputs: bytes actually received, and the length MODEL_BEGIN
    // declared. Both are registers the loader already owns.
    input  wire [31:0] received_length,
    input  wire [31:0] declared_length,

    // Check 3 input: the fingerprint field lifted out of the loaded image,
    // one 64-bit SPRAM word.
    input  wire [63:0] image_fingerprint,

    // Checks 4/5: the finaliser streams H0..H7 here; host_word is the
    // same-indexed word of the host digest, emitted by the core in lockstep.
    input  wire        start,
    input  wire [31:0] computed_word,
    input  wire        computed_valid,
    input  wire [31:0] host_word,

    output logic [2:0] word_index,
    output logic       busy,
    output logic       done,

    // One-hot outcome, evaluated in PROTOCOL.md's stated order.
    output logic       pass,
    output logic       err_image_length,
    output logic       err_image_identity,
    output logic       err_fingerprint,
    output logic       err_image_hash
);

    localparam logic [31:0] PINNED_IMAGE_BYTES = `BITGPT_IMAGE_BYTES;
    localparam logic [63:0] PINNED_FINGERPRINT = `BITGPT_FINGERPRINT;
    localparam logic [255:0] PINNED_IMAGE_SHA256 =
        `BITGPT_IMAGE_SHA256;

    // Big-endian word order: H0 is the most significant word of the digest.
    logic [31:0] pinned_word;
    always_comb begin
        case (word_index)
            3'd0: pinned_word = PINNED_IMAGE_SHA256[255:224];
            3'd1: pinned_word = PINNED_IMAGE_SHA256[223:192];
            3'd2: pinned_word = PINNED_IMAGE_SHA256[191:160];
            3'd3: pinned_word = PINNED_IMAGE_SHA256[159:128];
            3'd4: pinned_word = PINNED_IMAGE_SHA256[127:96];
            3'd5: pinned_word = PINNED_IMAGE_SHA256[95:64];
            3'd6: pinned_word = PINNED_IMAGE_SHA256[63:32];
            default: pinned_word = PINNED_IMAGE_SHA256[31:0];
        endcase
    end

    logic host_mismatch;
    logic pinned_mismatch;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            word_index      <= 3'd0;
            busy            <= 1'b0;
            done            <= 1'b0;
            host_mismatch   <= 1'b0;
            pinned_mismatch <= 1'b0;
        end else if (start) begin
            // Unconditional, so a run abandoned mid-sweep cannot wedge the next.
            word_index      <= 3'd0;
            busy            <= 1'b1;
            done            <= 1'b0;
            host_mismatch   <= 1'b0;
            pinned_mismatch <= 1'b0;
        end else if (busy && computed_valid) begin
            // Sticky across the eight words; no early exit, so the comparison
            // takes the same eight cycles whatever the data is.
            if (computed_word != host_word)   host_mismatch   <= 1'b1;
            if (computed_word != pinned_word) pinned_mismatch <= 1'b1;
            word_index <= word_index + 3'd1;
            if (word_index == 3'd7) begin
                busy <= 1'b0;
                done <= 1'b1;
            end
        end else begin
            done <= 1'b0;
        end
    end

    // Checks 1-3 are combinational against registers the loader already holds.
    wire length_short   = received_length   != declared_length;
    wire length_wrong   = declared_length   != PINNED_IMAGE_BYTES;
    wire fingerprint_ng = image_fingerprint != PINNED_FINGERPRINT;

    // PROTOCOL.md:1008 - "the device checks, in order". First failure wins,
    // and 1-4 name the likely cause before the opaque check 5 reports one.
    always_comb begin
        err_image_length   = 1'b0;
        err_image_identity = 1'b0;
        err_fingerprint    = 1'b0;
        err_image_hash     = 1'b0;
        pass               = 1'b0;
        if (done) begin
            if (length_short)          err_image_length   = 1'b1;
            else if (length_wrong)     err_image_identity = 1'b1;
            else if (fingerprint_ng)   err_fingerprint    = 1'b1;
            else if (host_mismatch)    err_image_hash     = 1'b1;
            else if (pinned_mismatch)  err_image_identity = 1'b1;
            else                       pass               = 1'b1;
        end
    end

endmodule

`default_nettype wire
