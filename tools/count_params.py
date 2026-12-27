#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Re-derive the pinned profile's parameter counts from the model header.

`models/manifest.json` publishes 39,584 parameters and 37,408 ternary weights.
Until this script existed, nothing produced those numbers: they were copied
into the manifest, the README and PROVENANCE.md by hand.  This reads the
byte-pinned header and counts them.

The counting rule, which is `ports/fpga/MEMORY.md`'s:

  * every element of an `int8_t` weight array is a **ternary weight**, and
    every one of them must be -1, 0 or +1;
  * every element of a `fixed_t` tensor array — the embeddings, the LayerNorm
    gains and biases, the projection biases — is a **Q16.48 parameter**;
  * the 13 `*_beta` scalars are *not* parameters.  They are derived
    quantization scales rather than trained values, and the manifest's count
    excludes them.  The packed image still carries all 13, so this script
    reports them separately and prints the image's value total as well;
  * the `LN1_W`, `QKV_W`, `FC1_B`, `QKV_W_BETA` … tables are arrays of
    pointers into the arrays already counted, so counting them would
    double-count;
  * `M_OP_IDS` and `M_OP_NAMES` describe the certified operation set, not the
    model.

  parameters = ternary weights + Q16.48 tensor values
             = 37,408 + 2,176 = 39,584
  image values = parameters + betas = 39,584 + 13 = 39,597

Every array's declared length is checked against the number of initializer
elements actually present, so a truncated or padded table fails here rather
than somewhere later.

Usage:

    tools/count_params.py                # print the breakdown
    tools/count_params.py --check        # assert the manifest, exit 1 on any
                                         # mismatch, print PARAMS=PASS on none
    tools/count_params.py --quiet        # totals only

Standard library only.  It parses the header as text and does not compile it;
the numbers therefore do not depend on a toolchain.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

if sys.version_info < (3, 10):
    sys.exit(f"Python 3.10 or newer is required, found {sys.version.split()[0]}. "
             "Pass PYTHON=<newer interpreter> to make.")

ROOT = Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "models" / "manifest.json"

# `static M_CONST int8_t qkv_w0[3072] = { ... };`
ARRAY = re.compile(
    r"^static\s+(?:M_CONST|const)\s+(int8_t|fixed_t)\s+"
    r"([A-Za-z_][A-Za-z0-9_]*)\s*\[\s*([0-9]+)\s*\]\s*=\s*\{",
    re.MULTILINE,
)
# `static const fixed_t qkv_w0_beta = 12825629667855LL;`
SCALAR = re.compile(
    r"^static\s+(?:M_CONST|const)\s+(fixed_t)\s+"
    r"([A-Za-z_][A-Za-z0-9_]*)\s*=\s*([^;]+);",
    re.MULTILINE,
)
INT8 = re.compile(r"^-?[0-9]+$")


class CountError(Exception):
    pass


def strip_comments(text: str) -> str:
    """Remove /* */ and // comments.  The header contains no string literals
    apart from M_OP_NAMES, which holds no comment markers."""
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", " ", text)


def initializer(text: str, open_brace: int) -> str:
    """Return the contents of the brace group that starts at open_brace."""
    depth = 0
    for i in range(open_brace, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[open_brace + 1 : i]
    raise CountError(f"unterminated initializer at offset {open_brace}")


def elements(body: str) -> list[str]:
    items = [item.strip() for item in body.split(",")]
    if items and items[-1] == "":  # trailing comma
        items.pop()
    return items


def parse(path: Path) -> tuple[list[dict], list[dict]]:
    text = strip_comments(path.read_text(encoding="utf-8"))
    arrays: list[dict] = []
    for match in ARRAY.finditer(text):
        ctype, name, declared = match.group(1), match.group(2), int(match.group(3))
        items = elements(initializer(text, match.end() - 1))
        if len(items) != declared:
            raise CountError(
                f"{name}: declared [{declared}] but the initializer has "
                f"{len(items)} elements")
        if ctype == "int8_t":
            for index, item in enumerate(items):
                if not INT8.match(item) or int(item) not in (-1, 0, 1):
                    raise CountError(
                        f"{name}[{index}] is {item!r}; ternary weights must be "
                        f"-1, 0 or +1")
        arrays.append({"name": name, "ctype": ctype, "count": declared})
    scalars = [
        {"name": match.group(2), "ctype": match.group(1)}
        for match in SCALAR.finditer(text)
    ]
    return arrays, scalars


def report(path: Path, quiet: bool) -> dict:
    arrays, scalars = parse(path)
    ternary = [a for a in arrays if a["ctype"] == "int8_t"]
    tensors = [a for a in arrays if a["ctype"] == "fixed_t"]
    betas = [s for s in scalars if s["name"].endswith("_beta")]
    other = [s for s in scalars if not s["name"].endswith("_beta")]
    if other:
        raise CountError(
            "unexpected fixed_t scalar(s) that are neither tensors nor betas: "
            + ", ".join(s["name"] for s in other))
    if not ternary or not tensors or not betas:
        raise CountError(f"{path} does not look like a model header")

    ternary_total = sum(a["count"] for a in ternary)
    tensor_total = sum(a["count"] for a in tensors)

    if not quiet:
        width = max(len(a["name"]) for a in arrays)
        print(f"model header: {path.relative_to(ROOT)}")
        print()
        print("ternary weight arrays (int8_t, values in {-1, 0, +1})")
        for a in ternary:
            print(f"  {a['name']:<{width}}  {a['count']:>7,}")
        print(f"  {'subtotal':<{width}}  {ternary_total:>7,}")
        print()
        print("Q16.48 tensor arrays (fixed_t)")
        for a in tensors:
            print(f"  {a['name']:<{width}}  {a['count']:>7,}")
        print(f"  {'subtotal':<{width}}  {tensor_total:>7,}")
        print()
        print(f"beta scales (fixed_t scalars, excluded from the parameter "
              f"count): {len(betas)}")
        print("  " + ", ".join(s["name"] for s in betas))
        print()

    print(f"parameters      = {ternary_total + tensor_total:,}"
          f"  ({ternary_total:,} ternary + {tensor_total:,} Q16.48)")
    print(f"ternary weights = {ternary_total:,}")
    print(f"image values    = {ternary_total + tensor_total + len(betas):,}"
          f"  (parameters + {len(betas)} betas)")
    return {
        "parameters": ternary_total + tensor_total,
        "ternary_weights": ternary_total,
        "betas": len(betas),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "header", nargs="?", type=Path,
        help="model header; default is the artifact named by "
             "models/manifest.json")
    parser.add_argument(
        "--check", action="store_true",
        help="compare the counts with models/manifest.json and fail on any "
             "mismatch")
    parser.add_argument("--quiet", action="store_true",
                        help="print the totals only")
    args = parser.parse_args(argv)

    manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
    header = args.header or (ROOT / manifest["artifact"])

    try:
        counts = report(header, args.quiet)
    except (CountError, OSError) as exc:
        print(f"PARAMS=FAIL {exc}", file=sys.stderr)
        return 1

    if not args.check:
        return 0

    failures = [
        f"{field}: header has {counts[field]:,}, manifest says "
        f"{manifest[field]:,}"
        for field in ("parameters", "ternary_weights")
        if counts[field] != manifest[field]
    ]
    if failures:
        for failure in failures:
            print(f"PARAMS=FAIL {failure}", file=sys.stderr)
        return 1
    print(f"PARAMS=PASS parameters={counts['parameters']} "
          f"ternary={counts['ternary_weights']} betas={counts['betas']} "
          f"model={manifest['model_id']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
