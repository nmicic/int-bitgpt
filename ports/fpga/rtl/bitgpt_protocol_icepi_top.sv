// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The F6 protocol device on the Icepi Zero (LFE5U-25F, CABGA256, 50 MHz).
// Board specifics only: the pins, the power-on reset, the heartbeat and the
// LEDs.  Everything the protocol means lives in bitgpt_protocol_top and below,
// so this file and the simulation top see the same device.
//
// CLOCK.  The 50 MHz oscillator on ball M1 drives the design directly; there is
// no PLL.  CLKS_PER_BIT is therefore 434 = round(50e6 / 115200), the divisor
// PROTOCOL.md:28-30 pins for this board and the one the identity headers
// publish in the HELLO_ACK (clock_hz 50000000, baud 115200).
//
// SERIAL DIRECTION.  The LPF names the two balls from the FT231X's point of
// view, which is the opposite of this module's: ports/fpga/constraints/
// icepi-zero.lpf says "FPGA transmits to the FT231X (the bridge's RXD) on K15;
// the bridge transmits to the FPGA on K16", so usb_tx (K15) is an output here
// and usb_rx (K16) an input.  That is not only the file's claim: BOARD.md
// records that bitgpt_sha256_icepi_top proved the transmit direction on K15 on
// silicon on 2026-09-05 (ICEPI_UART=PASS good=8 bad=0) and that
// bitgpt_model_end_icepi_top proved the receive direction on K16 the same day
// (MODEL_END_HOST=PASS cases=5 fails=0).  This top uses both, exactly as that
// second design does.
//
// NO EXTRA SYNCHRONIZER.  usb_rx crosses from the FT231X's clock into ours, but
// bitgpt_uart_rx already carries the two-flop synchronizer and edge detector
// (bitgpt_uart_rx.sv:32-45) and the device wires its rx port straight to it.
// Adding a second one here would only delay the start edge by two more cycles
// and shift the receiver's sampling window off centre, so the line goes to the
// device unbuffered.
//
// RESET.  From the configuration init state, the way every other Icepi top in
// this port does it: an eight-bit counter that stops at 128 released through
// the donor reset synchroniser, so the whole device sees a clean synchronous
// release.  The engine instance's own abandonment reset is inside the device.
//
// LEDS.  Active-high on this board (external pull-down; the LPF header and
// BOARD.md's board table both say so), so a bit reads out as written:
//
//   led[0]  heartbeat, bit HEARTBEAT_BIT of a free-running counter (1.34 s at
//           50 MHz) -- the design is alive and the clock is running
//   led[1]  busy: dev_state is LOADING (1) or RUNNING (3)
//   led[2]  ready: dev_state is READY (2), a model is loaded and verified
//   led[3]  trouble: dev_state is FAULT (4), or the last reply was an ERR
//   led[4]  the transmitter has a frame in flight
//
// They are REGISTERED, one flop each.  Two reasons.  The five sources are
// one-LUT functions of registers deep inside the device (dev_state and last_err
// are core registers, tx_busy is state != F_IDLE in bitgpt_frame_tx), so
// driving the pads from them puts combinational logic on the pin and lets the
// five bits arrive at different times within a cycle -- an eye reads a mix of
// two states rather than a snapshot.  A holding flop also ends the path at a
// register, so nothing in the LED cone can appear in a timing report.  It costs
// five flops and delays the LEDs by one cycle out of 50 million per second.
//
// This top proves configuration and the ECP5 flow for the protocol device.  It
// is not physical validation of the profile, which is F7; a board load says
// only that the bitstream configured.
module bitgpt_protocol_icepi_top #(
    parameter int unsigned CLKS_PER_BIT  = 434,  // 50 MHz / 115200
    parameter int unsigned HEARTBEAT_BIT = 25    // led[0] period 1.34 s at 50 MHz
) (
    input  wire       clk,     // 50 MHz, ball M1
    input  wire       usb_rx,  // the FT231X transmits to the FPGA, ball K16
    output wire       usb_tx,  // the FPGA transmits to the FT231X, ball K15
    output wire [4:0] led
);

    // ------------------------------------------------------------------ reset
    logic [7:0] por;
    initial por = 8'd0;
    always @(posedge clk) begin
        if (!por[7])
            por <= por + 8'd1;
    end

    wire rst_n;
    reset_synchronizer reset_sync (
        .clk(clk),
        .reset_n_async(por[7]),
        .reset_n_sync(rst_n)
    );

    // -------------------------------------------------------------- heartbeat
    logic [HEARTBEAT_BIT:0] heartbeat;
    initial heartbeat = '0;
    always @(posedge clk) begin
        heartbeat <= heartbeat + 1'b1;
    end

    // ----------------------------------------------------------- the device
    localparam [2:0] ST_LOADING = 3'd1, ST_READY = 3'd2,
                     ST_RUNNING = 3'd3, ST_FAULT = 3'd4;

    wire [2:0] dev_state;
    wire       tx_busy;
    wire       last_err;

    bitgpt_protocol_top #(.CLKS_PER_BIT(CLKS_PER_BIT)) device (
        .clk(clk),
        .rst_n(rst_n),
        .rx(usb_rx),
        .tx(usb_tx),
        .dev_state(dev_state),
        .tx_busy(tx_busy),
        .last_err(last_err)
    );

    // ----------------------------------------------------------------- leds
    logic [4:0] led_q;
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n)
            led_q <= 5'd0;
        else
            led_q <= {tx_busy,
                      (dev_state == ST_FAULT) || last_err,
                      (dev_state == ST_READY),
                      (dev_state == ST_LOADING) || (dev_state == ST_RUNNING),
                      heartbeat[HEARTBEAT_BIT]};
    end

    assign led = led_q;

endmodule

`default_nettype wire
