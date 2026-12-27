# Two trained checkpoints

Both models compute AND, OR, XOR, ADD and SUB on least-significant-bit-first
streams using the [integer forward pass](../include/bitgpt_model.h). Each has
39,584 parameters, including 37,408 ternary weights, and 13 additional scales.
The two exports have different learned weights and activation functions.

| | GELU | ReLU |
| --- | --- | --- |
| Original name | `alu_d32_s1337` | `alu_d32_relu_s1337` |
| Used for | [Mutations](../experiments/mutations/README.md) and [transformations](../experiments/transformations/README.md) | [Default C profile](../SPEC.md) and [FPGA](../ports/fpga/README.md) |
| Export | [GELU header](alu_d32_gelu_s1337.h) | [ReLU header](alu_d32_relu_s1337.h) |
| Compile-time selection | [experiments/model_int.h](../experiments/model_int.h) | [include/model_int.h](../include/model_int.h) |
| Diagnostic fingerprint | `2029174846cf3fa4` | `85a1925897161e9b` |
| Header SHA-256 | [Experiment manifest](../experiments/MANIFEST.sha256) | [Oracle manifest](../ORACLE.sha256) |
| Verify the unmodified model | `make prove-gelu` | `make prove` or `make prove-portable` |
| Calculator after `make calc` | `build/development/calc-gelu` | `build/development/calc` |

The [hardware profile](manifest.json) describes the ReLU export. Each
[certificate](../docs/CERTIFICATE.md) checks one specific checkpoint.
The diagnostic fingerprints exclude the scale constants. Use the complete
header hashes to identify the artifacts. The weights are distributed under
Apache-2.0 with the rest of the repository; the training and export code and
the original PyTorch checkpoints named in the headers are not part of this
release.

## Reproducing model selection

The experiment tools put `experiments/` first on the compiler's include
path. For a coordinate replay the generator takes the GELU header as input
and writes a new `model_int.h` in a temporary directory. The checker verifies
its stored SHA-256 before compiling. No command replaces a checked-in model.
The ReLU header stays at its original path so the hardware checks can enforce
their existing input hashes.

All commands in the table run from the project root. See the
[source and data notes](../PROVENANCE.md) for the roles of the archived
verification code and the additional replay tools.
