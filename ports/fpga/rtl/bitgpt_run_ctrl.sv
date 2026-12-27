// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Nenad Mićić

`default_nettype none

// The RUN controller: it owns the sequencer's command port, the protocol
// `cycles` counter of PROTOCOL.md:450-484, and the abandonment reset of
// PROTOCOL.md:1064-1069.
//
// CYCLES.  PROTOCOL.md:471-480 fixes the interval as half-open: `cycles` is the
// number of rising edges in [start, end), start being the edge that commits the
// key and enters RUNNING and end the edge on which the terminal result becomes
// available; the committing edge is counted and the latching edge is not, so an
// operation finishing on the very next edge reports 1.  That is implemented
// literally here: `start` sets the counter to 1 (it has just counted its own
// edge), every later edge with the controller busy and not terminating adds
// one, and the terminating edge adds nothing.  `done` is combinational so the
// core leaves RUNNING on the same edge that latches the count; the number of
// cycles in which dev_state reads RUNNING is then exactly `cycles`, which is
// the identity the testbench checks.
//
// ABANDONMENT.  An accepted ABORT, or a RESET arriving in RUNNING, must leave
// the engine able to accept the next RUN even though the sequencer is in the
// middle of a multi-million-cycle command and has no cancel input.  The engine
// instance -- sequencer, engine, lane port and the footprint bitgpt_ebr64's
// request FSM -- is therefore pulsed through its own reset for one cycle.  The
// pulse is REGISTERED, never a combinational AND of rst_n and the abort: the
// donor modules use `always_ff @(posedge clk or negedge rst_n)`, so a
// combinational reset could glitch.  Storage is untouched: bitgpt_ebr64's
// array has no reset (bitgpt_ebr64.sv:20-21), so the loaded image survives and
// the device returns to READY with its model intact.
//
// TOKEN INDEX.  `token` republishes the sequencer's in-flight token counter
// (bitgpt_sequencer.sv `run_token`) as the token index of PROTOCOL.md:314 and
// :412-413, qualified by this controller's own `running` flag so a reply built
// outside RUNNING reads zero.  The raw counter is cleared by the sequencer only
// when it accepts a command, so between this controller's commit edge and that
// accept -- R_ISSUE, at most a couple of cycles waiting for cmd_ready -- it
// still holds the previous RUN's final count.  No frame can be decoded in that
// window: the shortest frame is 6 wire bytes, 60 bit times, 26,040 cycles at
// CLKS_PER_BIT 434 (960 at the fast divisor 16), and the core only builds a
// reply after a whole frame has arrived.
module bitgpt_run_ctrl (
    input  wire         clk,
    input  wire         rst_n,

    // command from the protocol core
    input  wire         start,        // one cycle: the commit edge
    input  wire [4:0]   op_tok,       // model token ID for the operation
    input  wire [6:0]   width,        // 1..64, already validated
    input  wire [63:0]  a,
    input  wire [63:0]  b,
    input  wire         abandon,      // one cycle: ABORT or RESET accepted
    input  wire [31:0]  cmd_run_token, // sequencer's in-flight token counter

    output wire         running,
    output wire         done,         // combinational: the terminating edge
    output wire         fault,
    output wire [3:0]   fault_code,
    output wire         degenerate,
    output wire [63:0]  result,
    output wire [31:0]  tokens,
    output wire [31:0]  token,        // in-flight token index, 0 outside RUNNING
    output wire [63:0]  cycles,

    output logic        eng_rst_n,    // registered engine-instance reset

    // sequencer command port
    output logic        cmd_valid,
    input  wire         cmd_ready,
    output wire  [3:0]  cmd_kind,
    output wire  [63:0] cmd_arg0,
    output wire  [63:0] cmd_arg1,
    output wire  [63:0] cmd_arg2,
    input  wire         cmd_done,
    input  wire         cmd_fault,
    input  wire  [3:0]  cmd_fault_code,
    input  wire         cmd_degenerate,
    input  wire  [63:0] cmd_result_lo,
    input  wire  [63:0] cmd_result_hi
);

    localparam [3:0] CMD_RUN = 4'd9;

    typedef enum logic [1:0] { R_IDLE, R_ISSUE, R_WAIT } rstate_t;
    rstate_t     rstate;
    logic [63:0] cyc;
    logic [4:0]  r_op;
    logic [6:0]  r_w;
    logic [63:0] r_a;
    logic [63:0] r_b;

    assign running    = (rstate != R_IDLE);
    assign done       = (rstate == R_WAIT) && cmd_done;
    assign fault      = cmd_fault;
    assign fault_code = cmd_fault_code;
    assign degenerate = cmd_degenerate;
    assign result     = cmd_result_lo;
    assign tokens     = cmd_result_hi[31:0];
    assign token      = running ? cmd_run_token : 32'd0;
    assign cycles     = cyc;

    // bitgpt_sequencer.sv:396-402: kind 9 takes a in arg0, b in arg1, the
    // operation's token ID in arg2[4:0] and the width in arg2[14:8].
    assign cmd_kind = CMD_RUN;
    assign cmd_arg0 = r_a;
    assign cmd_arg1 = r_b;
    assign cmd_arg2 = {49'd0, r_w, 3'd0, r_op};

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rstate    <= R_IDLE;
            cmd_valid <= 1'b0;
            cyc       <= 64'd0;
            r_op      <= 5'd0;
            r_w       <= 7'd0;
            r_a       <= 64'd0;
            r_b       <= 64'd0;
            eng_rst_n <= 1'b0;
        end else begin
            eng_rst_n <= rst_n & ~abandon;

            if (start)
                cyc <= 64'd1;
            else if (running && !done)
                cyc <= cyc + 64'd1;

            if (abandon) begin
                rstate    <= R_IDLE;
                cmd_valid <= 1'b0;
            end else begin
                case (rstate)
                    R_IDLE: begin
                        if (start) begin
                            r_op      <= op_tok;
                            r_w       <= width;
                            r_a       <= a;
                            r_b       <= b;
                            cmd_valid <= 1'b1;
                            rstate    <= R_ISSUE;
                        end
                    end
                    R_ISSUE: begin
                        if (cmd_ready) begin
                            cmd_valid <= 1'b0;
                            rstate    <= R_WAIT;
                        end
                    end
                    R_WAIT: begin
                        if (cmd_done)
                            rstate <= R_IDLE;
                    end
                    default: rstate <= R_IDLE;
                endcase
            end
        end
    end

endmodule

`default_nettype wire
