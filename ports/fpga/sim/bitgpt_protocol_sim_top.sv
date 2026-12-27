// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Simulation top for the F6 protocol device: bitgpt_protocol_top's device with
// the observability the testbench needs to check what the transcript cannot
// spell out -- the engine's own cycle count behind the protocol's, the
// engine's readiness after an abandonment, and the receiver's dropped-frame
// counter for the frames PROTOCOL.md:1185-1190 says are discarded in silence.
//
// rx and tx are the raw serial lines, bit-banged 8N1 by the testbench at
// CLKS_PER_BIT cycles per bit; -GCLKS_PER_BIT overrides the 434 that
// PROTOCOL.md:28-30 pins for the Icepi Zero at 50 MHz.  Every port is 64 bits
// or narrower, the invariant sim/bitgpt_engine_sim_top.sv keeps.
module bitgpt_protocol_sim_top #(
    parameter int unsigned CLKS_PER_BIT = 434
) (
    input  wire        clk,
    input  wire        rst_n,
    input  wire        rx,
    output wire        tx,
    output wire [2:0]  dev_state,
    output wire        tx_busy,
    output wire        last_err,
    output wire [63:0] eng_cycles,
    output wire        eng_ready,
    output wire        eng_done,
    output wire [7:0]  dropped_frames,
    output wire        mem_fault,
    output wire        rx_frame_err,
    // The sequencer's raw in-flight token counter (PROTOCOL.md:314); the
    // testbench brackets each reply's token index between two samples of it.
    output wire [31:0] eng_token
);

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

endmodule

`default_nettype wire
