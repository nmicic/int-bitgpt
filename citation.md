# Citing Int-BitGPT

Mićić, Nenad (2026). *Int-BitGPT*. Software, models and experimental results, version 0.1.0. <https://github.com/nmicic/int-bitgpt> · [DOI](https://doi.org/10.5281/zenodo.25692137) · [All versions](https://doi.org/10.5281/zenodo.25692136)

[Tagged release](https://github.com/nmicic/int-bitgpt/releases/tag/v0.1.0) · [Download BibTeX](CITATION.bib) · [Citation metadata](CITATION.cff) · [Author ORCID](https://orcid.org/0009-0005-6816-8621)

Please include the release version (this release is 0.1.0) or the Git
revision you used. Identify the [checkpoint](models/README.md) and study for a
result specific to one model.

- The [weight mutations](experiments/mutations/README.md) and
  [coordinate transformations](experiments/transformations/README.md) use
  `alu_d32_s1337` (GELU).
- The [default C profile](models/manifest.json) and
  [FPGA port](ports/fpga/README.md) use `alu_d32_relu_s1337` (ReLU).

```bibtex
@software{micic2026intbitgpt,
  author = {Mićić, Nenad},
  title = {{Int-BitGPT}},
  year = {2026},
  version = {0.1.0},
  howpublished = {Computer software. https://github.com/nmicic/int-bitgpt},
  url = {https://github.com/nmicic/int-bitgpt/tree/v0.1.0},
  doi = {10.5281/zenodo.25692137},
  note = {Integer arithmetic transformers, verification, weight and coordinate experiments, and FPGA implementation}
}
```
