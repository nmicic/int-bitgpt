# FPGA RTL provenance

The whole port, F2 through F7, reuses only the small arithmetic and board
fragments listed here.  The donor boundary is read-only and pinned to
`int-llm-verilog@24a983d8fe3c3e14a053ccc8456616711bc7e44c`; the donor
repository's license at that commit is Apache-2.0, and every copied or forked
SystemVerilog file retains its Apache-2.0 SPDX declaration and copyright line.
Int-BitGPT itself is released under the Apache License 2.0: see `LICENSE` for
the terms and `NOTICE` for the attribution it requires.

No donor checkout is needed to build or test this repository. Every local
hash below is enforced by `DIRECT_DONOR_HASHES` or `FORK_HASHES` in
`ports/fpga/tools/f2_gate.py`. Source-origin revisions belong to the donor,
not this repository. The original donor commit predates the public export. All six copies and
the two pre-modification files match the hashes below at
[int-llm-verilog v0.1.0](https://github.com/nmicic/int-llm-verilog/tree/ceb9ac5c0cdb83f0969fae1be80584ed2df3960d).
The optional diff recipe uses this public revision.

## Byte-identical copies

Every gate run checks the local hashes below before invoking a tool.  These
files are byte-identical to `git show <donor-commit>:<donor-path>`; their
post-copy diff is empty.

| Local file | Donor path | SHA-256 | Use |
| --- | --- | --- | --- |
| `rtl/donor/limb_mul16.sv` | `rtl/common/limb_mul16.sv` | `72efc41634e1e23e2491d79c19d7e8cba0259a1c09457a97504c7c3d562dd8e7` | sole 16x16 DSP operation |
| `rtl/donor/limb_scratch_ram.sv` | `rtl/common/limb_scratch_ram.sv` | `4c080d5cbabc6b7ee472fe171f7f42f36c238b6cba2f5e89c5d55904323b887d` | one-EBR operand and divider scratch |
| `rtl/donor/reciprocal_divider.sv` | `rtl/common/reciprocal_divider.sv` | `f2ec1efac1a571a0dc50ba35909a7225e47f8f4753f0d537a9b2a9d3b463d6a5` | donor nonlinear reciprocal only; never general `fp_div` |
| `rtl/donor/wide_register_file.sv` | `rtl/common/wide_register_file.sv` | `4792a6fc58cbaffad2342b32673203904e11ca8fb846552053eba3f1edf29a60` | nonlinear work EBRs |
| `rtl/donor/reset_synchronizer.sv` | `rtl/ice40/reset_synchronizer.sv` | `4da89d6a4b0fac4caf698ef8813b1dd8c2302459eead1a1fea6baa43d2d9ecd3` | asynchronous board reset release |
| `constraints/icebreaker-v1.1a.pcf` | `constraints/icebreaker-v1.1a.pcf` | `7e2dec405c6180c55673ef6dcccd202382241047ea3edece138a6baf864dc4e1` | UP5K-SG48 iCEBreaker pins and 12 MHz clock |

## Modified copies

`rtl/bitgpt_wide_mul_serial.sv` forks
`rtl/common/wide_mul_serial.sv` (donor SHA-256
`8c25af54bf5421cda535bf931b32000d3eebcf78f4331e394b90bac2a5c03ac2`).
The local hash is
`d049441531702a722d09a0c1cf0ffc5ca9dfcb59bf061a7c8e24bb7fcee2c510`.
The diff renames the module, widens the emitted-limb index from two to three
bits, adds `SHIFT_FULL`, and emits all eight product limbs for exact signed
64x64-to-128 multiplication.  It does not add another multiplier.  With
stable `diff -u --label` labels, the complete post-copy diff SHA-256 is
`b42391e2d9565a47666393babfec00bd653b4dc91cef16e6a9749ad3b582d3c9`.

`rtl/bitgpt_nonlinear_controller.sv` forks
`rtl/common/fixed_math_engine.sv` (donor SHA-256
`2bc7a8ce0b2ad38ebb5eb0fd936ebce4ff5e4d32207f2d27d742231249e90477`).
The local hash is
`70e78b5be9e8d45265a4711fa57c3783a880c9923c9269e27aa40f0061af2fa6`.
The diff renames the module and lifts the donor's private multiplier request
and response onto ports.  `bitgpt_fixed_math_lane.sv` arbitrates those ports
with direct full-width multiplication, so safe-exp, inverse-square-root, and
the direct path share one physical `SB_MAC16`.  The controller still owns the
donor reciprocal used by its nonlinear sequence; the new general signed
divider, `rtl/bitgpt_signed_divider.sv`, is a separate BitGPT module that
adapts parts of the donor's `rtl/common/reciprocal_divider.sv`.  The complete
post-copy diff SHA-256, generated as described below, is
`c9f36e9d8aa684d92be6bb7c90ef08f2170eef0e8b474c9c1b50a7995a217c27`.

The diff hashes use exact labels: the donor path prefixed with `donor/`
and the local path prefixed with `ports/fpga/`. With `DONOR_CHECKOUT` set to a
donor checkout, this Bash/Zsh command generates the first diff (exit 1 means
the files differ, as expected):

```sh
diff -u --label donor/rtl/common/wide_mul_serial.sv \
  --label ports/fpga/rtl/bitgpt_wide_mul_serial.sv \
  <(git -C "$DONOR_CHECKOUT" show \
    ceb9ac5c0cdb83f0969fae1be80584ed2df3960d:rtl/common/wide_mul_serial.sv) \
  ports/fpga/rtl/bitgpt_wide_mul_serial.sv
```

The second hash comes from Python's `difflib.unified_diff` with the same
labels and its default three lines of context, applied to both files'
`readlines()` and hashed as the UTF-8 join of its output; that call also
reproduces the first hash.  Apple's `diff -u` aligns one hunk of the second
diff differently and gives another digest.

The F2 regression for both forks is strict Verilator lint, the compiled block
smoke in `sim/f2_blocks_tb.cpp`, isolated synthesis, full synthesis, and two
strict routed builds.  That regression establishes integration and fit, not
numeric parity.  Parity came from F3 onward, which checks these modules
against the pinned C oracle vector by vector inside the engine
(`F3_ENGINE.md`), and every later phase re-runs those vectors unchanged
(`F6_PROTOCOL.md`).
