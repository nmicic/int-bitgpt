// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// UP5K fit probe for the MODEL_END path, on the pins of the pinned iCEBreaker
// PCF: UART receiver, SHA-256, comparator and two LEDs.  The host speaks a raw
// byte protocol shaped like PROTOCOL.md's load sequence without the frame
// layer (that is F6's):
//
//   header   36 bytes, the MODEL_BEGIN payload: image length (4, big endian)
//            then the host's SHA-256 (32);
//   chunk    LEN (2, big endian, 1..65535) then LEN image bytes, repeated;
//   end      LEN = 0, which is MODEL_END.
//
// The reply is four characters: 'P' or 'F', one hex digit of flags
// {err_image_length, err_image_identity, err_fingerprint, err_image_hash},
// CR, LF.  Flag 8 is ERR_IMAGE_LENGTH, 4 ERR_IMAGE_IDENTITY, 2 ERR_FINGERPRINT
// and 1 ERR_IMAGE_HASH in section 9's numbering.  A run left waiting on the
// host for 2^IDLE_LOG2 cycles is discarded.  Bytes sent while the reply is in
// flight wait in the one-byte holding register and open the next run.  Green
// is the last verdict PASS, red the last verdict FAIL (both active-low).
// Gated by f2_gate.py's model_end arm; F2_FIT.md publishes the numbers.
module bitgpt_model_end_fit_top #(
    parameter int unsigned CLKS_PER_BIT = 104,   // 12 MHz / 115200
    parameter int unsigned IDLE_LOG2    = 22     // 350 ms at 12 MHz
) (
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

    // ------------------------------------------------------------------
    // UART in, one-byte holding register.
    // ------------------------------------------------------------------
    wire       rx_valid;
    wire [7:0] rx_data;
    wire       rx_frame_err;

    bitgpt_uart_rx #(.CLKS_PER_BIT(CLKS_PER_BIT)) uart_in (
        .clk(clk_12mhz),
        .rst_n(rst_n),
        .rx(uart_rx),
        .rx_valid(rx_valid),
        .rx_data(rx_data),
        .rx_frame_err(rx_frame_err)
    );

    typedef enum logic [2:0] {
        X_HEADER, X_LEN_HI, X_LEN_LO, X_DATA, X_WAIT, X_REPLY
    } xstate_t;
    xstate_t     xstate;
    logic        pend_valid;
    logic [7:0]  pend_data;
    logic [15:0] chunk_left;
    logic        end_pulse;
    logic [1:0]  ridx;
    logic        verdict_pass_q;
    logic        verdict_fail_q;
    logic [3:0]  verdict_flags_q;

    wire        path_idle, path_in_header, path_loading, path_finishing;
    wire        byte_ready;
    wire [31:0] declared_length, received_length;
    wire        digest_valid;
    wire [31:0] digest_word;
    wire        verdict_valid;
    wire        verdict_pass;
    wire [3:0]  verdict_flags;

    wire hdr_phase = path_idle || path_in_header;
    wire to_path   = pend_valid && (((xstate == X_HEADER) && hdr_phase) || (xstate == X_DATA));
    wire path_take = to_path && byte_ready;
    wire len_take  = pend_valid && ((xstate == X_LEN_HI) || (xstate == X_LEN_LO));
    wire take      = path_take || len_take;

    always_ff @(posedge clk_12mhz or negedge rst_n) begin
        if (!rst_n) begin
            pend_valid <= 1'b0;
            pend_data  <= 8'd0;
        end else if (rx_valid) begin
            pend_valid <= 1'b1;      // a byte still waiting is overwritten
            pend_data  <= rx_data;
        end else if (take) begin
            pend_valid <= 1'b0;
        end
    end

    // Idle timeout while a run waits on the host.
    wire waiting = (path_in_header || path_loading) &&
                   (xstate != X_WAIT) && (xstate != X_REPLY);
    logic [IDLE_LOG2:0] idle_cnt;
    always_ff @(posedge clk_12mhz or negedge rst_n) begin
        if (!rst_n)
            idle_cnt <= '0;
        else if (!waiting || take)
            idle_cnt <= '0;
        else
            idle_cnt <= idle_cnt + {{IDLE_LOG2{1'b0}}, 1'b1};
    end
    wire abort_run = idle_cnt[IDLE_LOG2];

    // ------------------------------------------------------------------
    // Chunk framing and the reply.
    // ------------------------------------------------------------------
    wire        tx_ready;
    logic [7:0] tx_data;
    wire        tx_valid  = (xstate == X_REPLY);
    wire        tx_accept = tx_valid && tx_ready;

    always_ff @(posedge clk_12mhz or negedge rst_n) begin
        if (!rst_n) begin
            xstate          <= X_HEADER;
            chunk_left      <= 16'd0;
            end_pulse       <= 1'b0;
            ridx            <= 2'd0;
            verdict_pass_q  <= 1'b0;
            verdict_fail_q  <= 1'b0;
            verdict_flags_q <= 4'd0;
        end else begin
            end_pulse <= 1'b0;
            if (abort_run) begin
                xstate <= X_HEADER;
            end else begin
                case (xstate)
                    X_HEADER: if (path_loading) xstate <= X_LEN_HI;
                    X_LEN_HI: if (len_take) begin
                        chunk_left[15:8] <= pend_data;
                        xstate           <= X_LEN_LO;
                    end
                    X_LEN_LO: if (len_take) begin
                        chunk_left[7:0] <= pend_data;
                        if ({chunk_left[15:8], pend_data} == 16'd0) begin
                            end_pulse <= 1'b1;
                            xstate    <= X_WAIT;
                        end else begin
                            xstate <= X_DATA;
                        end
                    end
                    X_DATA: if (path_take) begin
                        chunk_left <= chunk_left - 16'd1;
                        if (chunk_left == 16'd1) xstate <= X_LEN_HI;
                    end
                    X_WAIT: if (verdict_valid) begin
                        verdict_pass_q  <= verdict_pass;
                        verdict_fail_q  <= |verdict_flags;
                        verdict_flags_q <= verdict_flags;
                        ridx            <= 2'd0;
                        xstate          <= X_REPLY;
                    end
                    X_REPLY: if (tx_accept) begin
                        if (ridx == 2'd3) xstate <= X_HEADER;
                        else              ridx   <= ridx + 2'd1;
                    end
                    default: xstate <= X_HEADER;
                endcase
            end
        end
    end

    function automatic logic [7:0] hex_char(input logic [3:0] n);
        hex_char = (n < 4'd10) ? (8'h30 + {4'd0, n}) : (8'h57 + {4'd0, n});
    endfunction

    always_comb begin
        case (ridx)
            2'd0:    tx_data = verdict_pass_q ? 8'h50 : 8'h46;   // 'P' / 'F'
            2'd1:    tx_data = hex_char(verdict_flags_q);
            2'd2:    tx_data = 8'h0d;
            default: tx_data = 8'h0a;
        endcase
    end

    bitgpt_uart_tx #(.CLKS_PER_BIT(CLKS_PER_BIT)) uart_out (
        .clk(clk_12mhz),
        .rst_n(rst_n),
        .tx_valid(tx_valid),
        .tx_data(tx_data),
        .tx_ready(tx_ready),
        .tx(uart_tx)
    );

    // ------------------------------------------------------------------
    // The path.
    // ------------------------------------------------------------------
    bitgpt_model_end_path path (
        .clk(clk_12mhz),
        .rst_n(rst_n),
        .byte_valid(to_path),
        .byte_data(pend_data),
        .byte_ready(byte_ready),
        .end_pulse(end_pulse),
        .abort_run(abort_run),
        .idle(path_idle),
        .in_header(path_in_header),
        .loading(path_loading),
        .finishing(path_finishing),
        .declared_length(declared_length),
        .received_length(received_length),
        .digest_valid(digest_valid),
        .digest_word(digest_word),
        .verdict_valid(verdict_valid),
        .verdict_pass(verdict_pass),
        .verdict_flags(verdict_flags)
    );

    wire unused_ok = &{1'b0, rx_frame_err, path_finishing, declared_length,
                       received_length, digest_valid, digest_word};

    assign led_green_n = ~verdict_pass_q;
    assign led_red_n   = ~verdict_fail_q;

endmodule

`default_nettype wire
