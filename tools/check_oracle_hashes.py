#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Check the oracle or experiment files against their SHA-256 manifest."""

from __future__ import annotations

import argparse
import hashlib
import sys
from pathlib import Path

if sys.version_info < (3, 10):
    sys.exit(f"Python 3.10 or newer is required, found {sys.version.split()[0]}. "
             "Pass PYTHON=<newer interpreter> to make.")

ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--experiments", action="store_true")
    args = parser.parse_args()
    manifest = ROOT / ("experiments/MANIFEST.sha256" if args.experiments else "ORACLE.sha256")
    label = "EXPERIMENT_HASHES" if args.experiments else "ORACLE_HASHES"
    checked = set()
    for line_number, raw in enumerate(manifest.read_text().splitlines(), 1):
        if not raw.strip():
            continue
        try:
            expected, relative = raw.split("  ", 1)
        except ValueError as exc:
            raise SystemExit(f"{manifest}:{line_number}: malformed row") from exc
        path = ROOT / relative
        if relative in checked or not path.resolve().is_relative_to(ROOT) or not path.is_file():
            raise SystemExit(f"{label}=FAIL duplicate, missing or invalid path: {relative}")
        actual = hashlib.sha256(path.read_bytes()).hexdigest()
        if actual != expected:
            raise SystemExit(
                f"{label}=FAIL file={relative} expected={expected} actual={actual}"
            )
        checked.add(relative)
    if args.experiments:
        expected_files = {"models/alu_d32_gelu_s1337.h"}
        expected_files.update(
            p.relative_to(ROOT).as_posix()
            for p in (ROOT / "experiments").rglob("*")
            if p.suffix in {".c", ".h", ".py", ".csv"} and p.is_file()
        )
        if checked != expected_files:
            raise SystemExit(f"{label}=FAIL inventory mismatch: {sorted(checked ^ expected_files)}")
    elif len(checked) != 5:
        raise SystemExit(f"{label}=FAIL expected five files")
    print(f"{label}=PASS files={len(checked)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

