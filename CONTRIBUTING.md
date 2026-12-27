# Contributing

This is an independent hobby research project. Useful contributions include
reproducible defects, port measurements, counterexamples and clearly scoped
implementation improvements.

## Preserve the canonical oracle

The five files in [ORACLE.sha256](ORACLE.sha256) define the canonical oracle
and model. Keep them byte-identical; documentation corrections belong in
[ORACLE_ERRATA.md](ORACLE_ERRATA.md). The model-selection wrapper and FPGA
packer are also pinned by the FPGA checks. A new model or arithmetic format
needs a separately named profile and its own conformance evidence.

Retain [LICENSE](LICENSE), [NOTICE](NOTICE), source notices and truthful
[provenance](PROVENANCE.md). Copied and modified RTL has additional hashes
and attribution in [ports/fpga/PROVENANCE.md](ports/fpga/PROVENANCE.md).
Contributions are under Apache-2.0; use the appropriate SPDX declaration and
credit the actual copyright holder.

## Checks

```sh
make check-full image-check links-check f7-selftest
make replay
```

These need GCC or Clang, GNU Make and Python 3.10+. Host builds go under
`build/development/`. The experimental tools also use temporary directories.
Do not commit generated builds or local archives.

[Experiment sources and data](experiments/MANIFEST.sha256) are checked from
the root by `make experiments-manifest`. For a change to an experiment, explain
any change to its hashes. Keep recorded results separate from new measurements.
Use the [GELU checkpoint](models/README.md) for reproducing the two studies.
`make replay` reruns the readout study, battery follow-up and selected
single-weight and coordinate examples. Full single-weight regeneration is
explicit and expensive.

For an FPGA change, add directed vectors and run the relevant simulations.
If a gate-pinned input changes, `make f2-pins` prints the new input hashes;
update only the affected rows in `PINNED_INPUT_HASHES`, with an explanation
of the change. That updates identity, not proof of correctness. Changes to
donor-derived files also need updated provenance.

Before quoting exact FPGA results for a release commit, run:

```sh
make f2-gate f2-gate-ecp5 f6-gate
make f2-tamper f2-tamper-ecp5 f6-tamper
```

These require a clean committed tree and the pinned tools. See
[EVIDENCE.md](ports/fpga/EVIDENCE.md) for compatible-tool development builds,
exact-tool checks and the distinction between simulation and silicon.
Never present an older commit's PASS line as evidence for a new commit.

Comment-only changes still change source hashes and require verification
before renewed hardware claims. Do not assume equivalent source text implies
an identical routed bitstream without measuring it.

## Reports and measurements

State the exact source revision, command, compiler/tool versions, model profile,
inputs, expected and actual results. For a microcontroller port (none is
included yet), include the board/part, clock, binary hash, flash/RAM map, stack
high-water measurement and timing method. Keep finite samples separate from
exhaustive claims and identify what "exact" means: task result, logits,
intermediate state or artifact bytes.

Report security-sensitive material as described in [SECURITY.md](SECURITY.md).
