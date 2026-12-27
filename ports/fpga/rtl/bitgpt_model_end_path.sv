// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The MODEL_END path: the MODEL_BEGIN declaration, the image byte stream, the
// serialized SHA-256 and the five-check comparator behind one byte-stream
// interface, so the transport in front of it (the UART tops today, the frame
// layer at F6) only delivers bytes and marks the end of the image.
//
//   HEADER   36 bytes: image length (4, big-endian) then the host-declared
//            digest (32), the MODEL_BEGIN payload of PROTOCOL.md section 7.
//            The core is started after the length; the digest bytes go to its
//            host port.
//   LOADING  image bytes into the core; received_length counts them and the
//            fingerprint field (offsets 96..103) is lifted from the stream.
//            end_pulse is MODEL_END.
//   FINISH   padding, the final block(s), the output sweep, the comparator's
//            verdict, then back to HEADER.
//
// abort_run returns to HEADER from anywhere and discards everything; the next run's
// start resets the core and the comparator.  byte_ready is the downstream
// ready of the current state, so a producer with no buffer of its own (a UART
// receiver) must be paced by the link, which at 1 Mbaud it is: the core stalls
// the byte path for single cycles only.
`include "bitgpt_image_identity.vh"

module bitgpt_model_end_path (
    input  wire         clk,
    input  wire         rst_n,

    input  wire         byte_valid,
    input  wire [7:0]   byte_data,
    output logic        byte_ready,
    input  wire         end_pulse,        // MODEL_END: no more image bytes
    input  wire         abort_run,

    output logic        idle,             // waiting for the first header byte
    output logic        in_header,
    output logic        loading,
    output logic        finishing,
    output logic [31:0] declared_length,
    output logic [31:0] received_length,

    output wire         digest_valid,     // the eight computed words, H0 first
    output wire [31:0]  digest_word,

    output logic        verdict_valid,    // one pulse per run
    output logic        verdict_pass,
    output logic [3:0]  verdict_flags     // {err_image_length, err_image_identity, err_fingerprint, err_image_hash}
);

    typedef enum logic [1:0] { S_HEADER, S_START, S_LOADING, S_FINISH } state_t;
    state_t      state;
    logic [5:0]  hdr_idx;
    logic        finish;
    logic [63:0] image_fingerprint;

    wire        host_ready;
    wire        in_ready;
    wire        core_busy;
    wire        core_done;
    wire [31:0] host_word;

    // start is high for exactly the S_START cycle, in which no byte is
    // accepted, so it cannot race the first host digest byte.
    wire start      = (state == S_START);
    wire hdr_length = (state == S_HEADER) && (hdr_idx < 6'd4);
    wire hdr_digest = (state == S_HEADER) && (hdr_idx >= 6'd4);
    wire host_valid = byte_valid && hdr_digest;
    wire in_valid   = byte_valid && (state == S_LOADING);
    wire accept     = byte_valid && byte_ready;

    always_comb begin
        case (state)
            S_HEADER:  byte_ready = hdr_length ? 1'b1 : host_ready;
            S_LOADING: byte_ready = in_ready;
            default:   byte_ready = 1'b0;
        endcase
    end

    wire        cmp_done;
    wire        cmp_busy;
    wire        cmp_pass;
    wire [2:0]  cmp_word_index;
    wire [3:0]  cmp_flags;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            state             <= S_HEADER;
            hdr_idx           <= 6'd0;
            finish            <= 1'b0;
            declared_length   <= 32'd0;
            received_length   <= 32'd0;
            image_fingerprint <= 64'd0;
            verdict_valid     <= 1'b0;
            verdict_pass      <= 1'b0;
            verdict_flags     <= 4'd0;
        end else begin
            verdict_valid <= 1'b0;
            if (abort_run) begin
                state   <= S_HEADER;
                hdr_idx <= 6'd0;
                finish  <= 1'b0;
            end else begin
                case (state)
                    S_HEADER: begin
                        if (accept) begin
                            hdr_idx <= hdr_idx + 6'd1;
                            if (hdr_length)
                                declared_length <= {declared_length[23:0], byte_data};
                            if (hdr_idx == 6'd3)
                                state <= S_START;
                            if (hdr_idx == 6'd35) begin
                                state           <= S_LOADING;
                                received_length <= 32'd0;
                                hdr_idx         <= 6'd0;
                            end
                        end
                    end
                    S_START: state <= S_HEADER;   // the start cycle
                    S_LOADING: begin
                        if (accept) begin
                            received_length <= received_length + 32'd1;
                            if (received_length >= 32'd96 && received_length <= 32'd103)
                                image_fingerprint <= {image_fingerprint[55:0], byte_data};
                        end
                        if (end_pulse) begin
                            finish <= 1'b1;
                            state  <= S_FINISH;
                        end
                    end
                    S_FINISH: begin
                        if (cmp_done) begin
                            verdict_valid <= 1'b1;
                            verdict_pass  <= cmp_pass;
                            verdict_flags <= cmp_flags;
                            finish        <= 1'b0;
                            state         <= S_HEADER;
                        end
                    end
                    default: state <= S_HEADER;
                endcase
            end
        end
    end

    assign idle      = (state == S_HEADER) && (hdr_idx == 6'd0);
    assign in_header = ((state == S_HEADER) && (hdr_idx != 6'd0)) || (state == S_START);
    assign loading   = (state == S_LOADING);
    assign finishing = (state == S_FINISH);

    bitgpt_sha256_serial core (
        .clk(clk),
        .rst_n(rst_n),
        .start(start),
        .in_valid(in_valid),
        .in_byte(byte_data),
        .in_ready(in_ready),
        .finish(finish),
        .host_valid(host_valid),
        .host_byte(byte_data),
        .host_ready(host_ready),
        .busy(core_busy),
        .digest_valid(digest_valid),
        .digest_word(digest_word),
        .host_word(host_word),
        .done(core_done)
    );

    bitgpt_model_end_check cmp (
        .clk(clk),
        .rst_n(rst_n),
        .received_length(received_length),
        .declared_length(declared_length),
        .image_fingerprint(image_fingerprint),
        .start(start),
        .computed_word(digest_word),
        .computed_valid(digest_valid),
        .host_word(host_word),
        .word_index(cmp_word_index),
        .busy(cmp_busy),
        .done(cmp_done),
        .pass(cmp_pass),
        .err_image_length(cmp_flags[3]),
        .err_image_identity(cmp_flags[2]),
        .err_fingerprint(cmp_flags[1]),
        .err_image_hash(cmp_flags[0])
    );

    wire unused_ok = &{1'b0, core_busy, core_done, cmp_busy, cmp_word_index};

endmodule

`default_nettype wire
