// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none
`include "bitgpt_image_identity.vh"

// F2 architectural fit top for iCE40UP5K-SG48. This is deliberately not a
// protocol or inference top. It retains and exercises the exact memory
// organizations and arithmetic blocks that dominate the planned design so
// synthesis and strict place/route can answer the early feasibility question.
//
// With BITGPT_F2_MEMORY_EBR defined (the ECP5 retarget, bitgpt_f2_icepi_top)
// the SPRAM gang is replaced by the footprint-sized bitgpt_ebr64 behind the
// same contract, and its bounds fault joins the red LED.  A define rather
// than a parameter, so the iCE40 flow reads text identical to before T5 and
// its pinned netlist cannot move.
module bitgpt_f2_fit_top (
    input  wire clk_12mhz,
    input  wire reset_n,
    input  wire uart_rx,
    output wire uart_tx,
    output wire led_red_n,
    output wire led_green_n
);

    localparam logic [31:0] PINNED_IMAGE_BYTES =
        `BITGPT_IMAGE_BYTES;
    localparam logic [255:0] PINNED_IMAGE_SHA256 =
        `BITGPT_IMAGE_SHA256;

    wire rst_n;
    reset_synchronizer reset_sync (
        .clk(clk_12mhz),
        .reset_n_async(reset_n),
        .reset_n_sync(rst_n)
    );

    logic [63:0] probe_state;
    logic [5:0] ternary_index;

    // The full resident model plus K/V state: four physical SPRAMs ganged
    // into one 64-bit word port, exactly as MEMORY.md specifies.
    wire spram_req_ready;
    wire spram_rsp_valid;
    wire [63:0] spram_read_data;
`ifdef BITGPT_F2_MEMORY_EBR
    // ECP5: the same contract from inferred block RAM sized to the
    // 37,616-byte footprint (5,120 words).  The LFSR address covers all
    // 16,384 words, so the bounds fault is exercised and made visible.
    wire spram_fault;
    bitgpt_ebr64 #(.WORDS(5120)) model_and_state (
        .clk(clk_12mhz),
        .rst_n(rst_n),
        .req_valid(1'b1),
        .req_ready(spram_req_ready),
        .req_write(probe_state[0]),
        .req_address(probe_state[13:0]),
        .req_write_data(probe_state),
        .req_write_mask(8'hff),
        .rsp_valid(spram_rsp_valid),
        .rsp_ready(1'b1),
        .rsp_read_data(spram_read_data),
        .fault(spram_fault)
    );
`else
    bitgpt_spram64 model_and_state (
        .clk(clk_12mhz),
        .rst_n(rst_n),
        .req_valid(1'b1),
        .req_ready(spram_req_ready),
        .req_write(probe_state[0]),
        .req_address(probe_state[13:0]),
        .req_write_data(probe_state),
        .req_write_mask(8'hff),
        .rsp_valid(spram_rsp_valid),
        .rsp_ready(1'b1),
        .rsp_read_data(spram_read_data)
    );
`endif

    // The 21-EBR organization from MEMORY.md:
    //   512x64 activation arena = 8 blocks
    //   256x64 normalized values = 4
    //   128x8 quantized values = 1
    //   256x64 scores/logits/result = 4
    //   four independently addressed byte memories = 4
    wire [63:0] activation_read_data;
    wire [63:0] normalized_read_data;
    wire [7:0] quantized_read_data;
    wire [63:0] scalar_read_data;
    wire [7:0] transport_read_data [0:3];

    bitgpt_ebr_bank #(.WIDTH(64), .ADDRESS_BITS(9)) activation_arena (
        .clk(clk_12mhz),
        .read_enable(1'b1),
        .read_address(probe_state[8:0]),
        .read_data(activation_read_data),
        .write_enable(1'b1),
        .write_address(probe_state[17:9]),
        .write_data(probe_state)
    );

    bitgpt_ebr_bank #(.WIDTH(64), .ADDRESS_BITS(8)) normalized_arena (
        .clk(clk_12mhz),
        .read_enable(1'b1),
        .read_address(probe_state[25:18]),
        .read_data(normalized_read_data),
        .write_enable(1'b1),
        .write_address(probe_state[33:26]),
        .write_data({probe_state[31:0], probe_state[63:32]})
    );

    bitgpt_ebr_bank #(.WIDTH(8), .ADDRESS_BITS(7)) quantized_arena (
        .clk(clk_12mhz),
        .read_enable(1'b1),
        .read_address(probe_state[40:34]),
        .read_data(quantized_read_data),
        .write_enable(1'b1),
        .write_address(probe_state[47:41]),
        .write_data(probe_state[55:48] ^ 8'h8d)
    );

    bitgpt_ebr_bank #(.WIDTH(64), .ADDRESS_BITS(8)) scalar_arena (
        .clk(clk_12mhz),
        .read_enable(1'b1),
        .read_address(probe_state[15:8]),
        .read_data(scalar_read_data),
        .write_enable(1'b1),
        .write_address(probe_state[23:16]),
        .write_data({probe_state[7:0], probe_state[63:8]})
    );

    genvar transport_bank;
    generate
        for (transport_bank = 0; transport_bank < 4;
             transport_bank = transport_bank + 1) begin : g_transport
            bitgpt_ebr_bank #(.WIDTH(8), .ADDRESS_BITS(8)) transport_memory (
                .clk(clk_12mhz),
                .read_enable(1'b1),
                .read_address(probe_state[7:0] ^
                    (8'h31 * transport_bank)),
                .read_data(transport_read_data[transport_bank]),
                .write_enable(1'b1),
                .write_address(probe_state[15:8] ^
                    (8'h53 * transport_bank)),
                .write_data(probe_state[23:16] ^
                    (8'ha7 + transport_bank))
            );
        end
    endgenerate

    // One real packed-code lane. Dynamic memory outputs feed both operands so
    // no part of the decoder or int32 accumulation can be optimized away.
    logic [1:0] selected_ternary_code;
    always_comb begin
        case (ternary_index[1:0])
            2'd0: selected_ternary_code = spram_read_data[1:0];
            2'd1: selected_ternary_code = spram_read_data[3:2];
            2'd2: selected_ternary_code = spram_read_data[5:4];
            default: selected_ternary_code = spram_read_data[7:6];
        endcase
    end

    wire ternary_in_ready;
    wire ternary_result_valid;
    wire signed [31:0] ternary_result;
    wire ternary_invalid;
    bitgpt_ternary_accumulator ternary_lane (
        .clk(clk_12mhz),
        .rst_n(rst_n),
        .in_valid(1'b1),
        .in_ready(ternary_in_ready),
        .in_start(ternary_index == 6'd0),
        .in_last(ternary_index == 6'd31),
        .in_code(selected_ternary_code),
        .in_activation(quantized_read_data),
        .result_valid(ternary_result_valid),
        .result_ready(1'b1),
        .result(ternary_result),
        .invalid_code(ternary_invalid)
    );

    // The complete shared arithmetic lane cycles through every opcode,
    // including both nonlinear operations and both wide operations.
    logic math_req_valid;
    wire math_req_ready;
    logic [2:0] math_op;
    wire math_rsp_valid;
    wire [15:0] math_rsp_limb;
    wire [2:0] math_rsp_limb_index;
    wire math_rsp_last;
    wire math_divide_by_zero;
    wire math_internal_error;
    logic math_waiting;
    logic [15:0] held_math_limb;

    logic [127:0] math_request_a;
    logic [127:0] math_request_b;
    always_comb begin
        math_request_a = {{64{probe_state[63]}}, probe_state};
        math_request_b = {{64{probe_state[62]}},
                          {probe_state[62:0], 1'b1}};
        if ((math_op == 3'd1) || (math_op == 3'd3))
            math_request_a = {~probe_state, probe_state};
    end

    bitgpt_fixed_math_lane math_lane (
        .clk(clk_12mhz),
        .rst_n(rst_n),
        .req_valid(math_req_valid),
        .req_ready(math_req_ready),
        .req_op(math_op),
        .req_a(math_request_a),
        .req_b(math_request_b),
        .rsp_valid(math_rsp_valid),
        .rsp_ready(1'b1),
        .rsp_limb(math_rsp_limb),
        .rsp_limb_index(math_rsp_limb_index),
        .rsp_last(math_rsp_last),
        .rsp_divide_by_zero(math_divide_by_zero),
        .rsp_internal_error(math_internal_error)
    );

    always_ff @(posedge clk_12mhz or negedge rst_n) begin
        if (!rst_n) begin
            probe_state <= 64'h9e37_79b9_7f4a_7c15;
            ternary_index <= 6'd0;
            math_req_valid <= 1'b0;
            math_op <= 3'd0;
            math_waiting <= 1'b0;
            held_math_limb <= 16'd0;
        end else begin
            // The lane's request contract is hold-until-ready. Freeze this
            // synthetic operand source while a request is being ingested.
            if (!math_req_valid)
                probe_state <= {
                    probe_state[62:0],
                    probe_state[63] ^ probe_state[62] ^
                    probe_state[60] ^ probe_state[59] ^ uart_rx
                };

            if (ternary_in_ready) begin
                if (ternary_index == 6'd31)
                    ternary_index <= 6'd0;
                else
                    ternary_index <= ternary_index + 6'd1;
            end

            if (!math_req_valid && !math_waiting)
                math_req_valid <= 1'b1;
            if (math_req_valid && math_req_ready) begin
                math_req_valid <= 1'b0;
                math_waiting <= 1'b1;
            end
            if (math_rsp_valid) begin
                held_math_limb <= math_rsp_limb ^
                    {13'd0, math_rsp_limb_index};
                if (math_rsp_last) begin
                    math_waiting <= 1'b0;
                    if (math_op == 3'd5)
                        math_op <= 3'd0;
                    else
                        math_op <= math_op + 3'd1;
                end
            end
        end
    end

    wire [5:0] observe_index = probe_state[5:0];
    wire [2:0] observe_byte_index = probe_state[8:6];
    assign uart_tx =
        spram_read_data[observe_index] ^
        activation_read_data[observe_index] ^
        normalized_read_data[observe_index] ^
        scalar_read_data[observe_index] ^
        held_math_limb[probe_state[3:0]] ^
        ternary_result[observe_index[4:0]] ^
        quantized_read_data[observe_byte_index] ^
        transport_read_data[0][observe_byte_index] ^
        transport_read_data[1][observe_byte_index] ^
        transport_read_data[2][observe_byte_index] ^
        transport_read_data[3][observe_byte_index] ^
        spram_rsp_valid ^ spram_req_ready ^
        PINNED_IMAGE_BYTES[0] ^ PINNED_IMAGE_SHA256[0];

`ifdef BITGPT_F2_MEMORY_EBR
    assign led_red_n = ~(math_divide_by_zero |
                         math_internal_error |
                         ternary_invalid |
                         spram_fault);
`else
    assign led_red_n = ~(math_divide_by_zero |
                         math_internal_error |
                         ternary_invalid);
`endif
    assign led_green_n = ~(math_req_valid |
                           math_waiting |
                           ternary_result_valid);

endmodule

`default_nettype wire
