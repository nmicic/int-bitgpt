// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// Simulation and lint model of the UltraPlus single-port RAM primitive.
//
// This file exists so bitgpt_spram64 and bitgpt_f2_fit_top can be linted and
// simulated at all; yosys substitutes the real SB_SPRAM256KA during synthesis
// and this model is never part of a synthesis or place-and-route source list.
//
// Its behaviour follows the vendor model yosys ships in ice40/cells_sim.v:
// a synchronous 16,384 x 16 array with nibble-granular masked writes and a
// registered read port; a write cycle drives DATAOUT to X, STANDBY drives it
// to X, and SLEEP or POWEROFF low clears it.  Verilator has no X, so the
// unknowns are modelled as a deterministic poison: the bitwise complement of
// the word just written, or POISON.  An adapter that publishes DATAOUT after
// a write therefore returns visibly wrong data.  The previous version of this
// model held DATAOUT across writes, which is exactly the divergence that let
// such a bug pass.  The clear on SLEEP/POWEROFF is modelled synchronously; the
// adapter ties both off.  The real primitive powers up unknown, so nothing
// here initialises the array.
module SB_SPRAM256KA (
    input  wire [13:0] ADDRESS,
    input  wire [15:0] DATAIN,
    input  wire [3:0]  MASKWREN,
    input  wire        WREN,
    input  wire        CHIPSELECT,
    input  wire        CLOCK,
    input  wire        STANDBY,
    input  wire        SLEEP,
    input  wire        POWEROFF,
    output reg  [15:0] DATAOUT
);

    localparam [15:0] POISON = 16'hdead;

    // Named 'array' rather than 'storage': the adapter instantiates this
    // module under the instance name storage, and the two would collide.
    reg [15:0] array [0:16383];

    always @(posedge CLOCK) begin
        // POWEROFF is active low: the array only responds while it is high.
        if (SLEEP || !POWEROFF) begin
            DATAOUT <= 16'd0;
        end else if (STANDBY) begin
            DATAOUT <= POISON;
        end else if (CHIPSELECT) begin
            if (WREN) begin
                if (MASKWREN[0]) array[ADDRESS][3:0]   <= DATAIN[3:0];
                if (MASKWREN[1]) array[ADDRESS][7:4]   <= DATAIN[7:4];
                if (MASKWREN[2]) array[ADDRESS][11:8]  <= DATAIN[11:8];
                if (MASKWREN[3]) array[ADDRESS][15:12] <= DATAIN[15:12];
                DATAOUT <= ~DATAIN;
            end else begin
                DATAOUT <= array[ADDRESS];
            end
        end
    end

endmodule

`default_nettype wire
