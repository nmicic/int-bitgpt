// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The synthesizable protocol device: a clock, a reset, one serial pair and
// three status signals a board top can wire to LEDs.  No board specifics live
// here -- no PLL, no pin names, no reset synchronizer -- so the same module
// serves the F6 simulation and whatever board top F7 builds around it.
//
// dev_state is the five-state machine of PROTOCOL.md:600-620 (0 IDLE,
// 1 LOADING, 2 READY, 3 RUNNING, 4 FAULT).  last_err is a level, not a pulse:
// it is set when the device answers with ERR and cleared by the next reply
// that is not an ERR (PROTOCOL.md:1223 keeps the negotiation latch separate
// from it, so this is device status only and carries no protocol meaning).
module bitgpt_protocol_top #(
    parameter int unsigned CLKS_PER_BIT = 434
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        rx,
    output wire        tx,
    output wire [2:0]  dev_state,
    output wire        tx_busy,
    output wire        last_err
);

    // The device's observability outputs are not brought to pins: a board top
    // that wants them can instantiate bitgpt_protocol_device directly.
    wire [63:0] eng_cycles;
    wire        eng_ready;
    wire        eng_done;
    wire [7:0]  dropped_frames;
    wire        mem_fault;
    wire        rx_frame_err;
    wire [31:0] eng_token;

    bitgpt_protocol_device #(.CLKS_PER_BIT(CLKS_PER_BIT)) device (
        .clk(clk),
        .rst_n(rst_n),
        .rx(rx),
        .tx(tx),
        .dev_state(dev_state),
        .tx_busy(tx_busy),
        .last_err(last_err),
        .eng_cycles(eng_cycles),
        .eng_ready(eng_ready),
        .eng_done(eng_done),
        .dropped_frames(dropped_frames),
        .mem_fault(mem_fault),
        .rx_frame_err(rx_frame_err),
        .eng_token(eng_token)
    );

    wire unused_ok = &{1'b0, eng_cycles, eng_ready, eng_done, dropped_frames,
                       mem_fault, rx_frame_err, eng_token};

endmodule

`default_nettype wire
