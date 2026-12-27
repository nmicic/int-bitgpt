# SPDX-License-Identifier: Apache-2.0
"""Check the recorded coordinate families, or replay one variant in a temporary directory."""

import argparse
import csv
import hashlib
import os
import re
import shlex
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

if sys.version_info < (3, 10):
    raise SystemExit(
        f"Python 3.10 or newer is required, found {sys.version.split()[0]}. "
        "Pass PYTHON=<newer interpreter> to make."
    )

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parents[1]
HEADER = REPO / "models/alu_d32_gelu_s1337.h"
CC = shlex.split(os.environ.get("CC", "cc"))
N = 121508
MODEL = "18cb0b41c34465a8fbe30671a7907c4d006af1c58ae7bdd035a4758d2bf758b8"
PARENT_ROWS = "b5218d857d512c1b081e2d8143e3498145a08f2e5caf8d7a9cf09b43ebde6659"
CERT = "CERTIFICATE: all selected ops proven exact"
REJECT = "NO CERTIFICATE"


def check(ok, message):
    if not ok:
        raise SystemExit(message)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def records():
    check(digest(HEADER) == MODEL, "Wrong parent model")
    with (ROOT / "results/coordinates.csv").open(newline="") as src:
        items = list(csv.DictReader(src))
    keyed = {(r["family"], int(r["first"]), int(r["count"])): r for r in items}
    expected = {
        (f, i, n) for f, n in [("swap", 2), ("single", 1), ("pair", 2)] for i in range(33 - n)
    }
    expected.update(("prefix", 0, k) for k in [*range(3, 17), 32])
    check(len(keyed) == len(items) and set(keyed) == expected, "Unexpected coordinate coverage")
    for key, r in keyed.items():
        family, _, n = key
        fail = int(r["failures"])
        check(0 <= fail <= N and fail == int(r["decision_changes"]), f"Failure count at {key}")
        check(r["verdict"] == ("NOCERT" if fail else "CERT"), f"Verdict at {key}")
        check(fail == 0 or family == "prefix", f"Unexpected failure at {key}")
        check(
            int(r["equal_rows"]) == (N if family == "swap" else 118007 if n == 32 else 0),
            f"Logit equality at {key}",
        )
        check(
            re.fullmatch("[0-9a-f]{64}", r["header_sha256"])
            and re.fullmatch("[0-9a-f]{16}", r["fingerprint"]),
            f"Model identity at {key}",
        )
    check(
        [int(keyed["prefix", 0, n]["failures"]) for n in [*range(3, 17), 32]]
        == [0, 0, 0, 0, 18, 0, 47, 2, 50, 0, 6, 35, 1211, 7, 0],
        "Prefix results changed",
    )
    print("31 swaps, 32 single flips, 31 adjacent pairs and 15 prefixes checked.")
    print("Prefix length and failed verification rows")
    print("  ".join(f"{n}={keyed['prefix', 0, n]['failures']}" for n in [*range(3, 17), 32]))
    return keyed


def build_header(work, key, record):
    family, start, n = key
    model = work / "model_int.h"
    flag = "--transpose" if family == "swap" else "--signflip"
    for j in range(start, start + (1 if family == "swap" else n)):
        tmp = work / "next.h"
        sp.run(
            [sys.executable, ROOT / "gen_gauge.py", model, tmp, flag, str(j)],
            stdout=sp.DEVNULL,
            check=True,
        )
        tmp.replace(model)
    check(digest(model) == record["header_sha256"], "Generated header differs from the original")


def run(work, filename, record=None):
    sp.run(
        [
            *CC,
            "-O2",
            "-fwrapv",
            "-DM_E2DUMP",
            "-I",
            work,
            "-I",
            REPO / "include",
            ROOT / "bitgpt_e2dump.c",
            "-o",
            work / "dump",
        ],
        cwd=work,
        check=True,
    )
    with (work / filename).open("wb") as stream:
        rc = sp.run([work / "dump"], stdout=stream, cwd=work, check=False).returncode
    fail = int(record["failures"]) if record else 0
    fp = record["fingerprint"] if record else "2029174846cf3fa4"
    lines, h = [], hashlib.sha256()
    with (work / filename).open("rb") as src:
        for line in src:
            if line.startswith(b"E2 "):
                h.update(line)
            else:
                lines.append(line.decode().strip())
    check(
        rc == int(fail != 0) and lines and lines[-1] == (REJECT if fail else CERT),
        "Unexpected certificate or exit code",
    )
    check(lines[0].startswith("model fingerprint " + fp + " "), "Wrong model fingerprint")
    by_op = [
        tuple(map(int, m))
        for line in lines
        for m in re.findall(
            r"base +(\d+) contexts (\d+) fail \| step +(\d+) contexts (\d+) fail", line
        )
    ]
    check(
        [(b, s) for b, _, s, _ in by_op] == [(1364, 16384)] * 3 + [(1364, 32768)] * 2
        and sum(b + s for _, b, _, s in by_op) == fail,
        "Verifier row count mismatch",
    )
    if record is None:
        check(h.hexdigest() == PARENT_ROWS, "Parent logit dump changed")


def logits(path):
    with path.open("rb") as src:
        for line in src:
            if line.startswith(b"E2 "):
                key, raw = line.rstrip().split(b" margin=")
                margin, values = raw.split(b" logits=")
                check(
                    re.fullmatch(rb"[0-9a-f]{16}(?:,[0-9a-f]{16}){16}", values), "Malformed logits"
                )
                a, b = (int(x, 16) for x in values.split(b",")[1:3])
                sign = 1 << 63
                check(int(margin) == (b ^ sign) - (a ^ sign), "Inconsistent margin")
                yield key, values, int(margin) > 0


def example(row):
    with tempfile.TemporaryDirectory() as td:
        w = Path(td)
        shutil.copyfile(HEADER, w / "model_int.h")
        for label, answer in [("Parent", 76), ("First 16 flipped", 12)]:
            if answer == 12:
                build_header(w, ("prefix", 0, 16), row)
            sp.run(
                [*CC, "-O2", "-fwrapv", "-I", w, "-I", REPO / "include"]
                + [ROOT / "example.c", "-o", w / "add"],
                check=True,
            )
            got = sp.check_output([w / "add"], text=True).strip()
            check(got == str(answer), "Unexpected seven-bit addition")
            print(f"{label} gave {got} for 7-bit ADD(62,14).")


def replay(key, row):
    with tempfile.TemporaryDirectory() as td:
        w = Path(td)
        shutil.copyfile(HEADER, w / "model_int.h")
        run(w, "parent")
        build_header(w, key, row)
        run(w, "variant", row)
        n = equal = diff = 0
        for a, b in zip(logits(w / "parent"), logits(w / "variant"), strict=True):
            check(a[0] == b[0], "Different verifier keys")
            n += 1
            equal += a[1] == b[1]
            diff += a[2] != b[2]
        check(
            (n, equal, diff) == (N, int(row["equal_rows"]), int(row["decision_changes"])),
            "Recorded output comparison did not reproduce",
        )
        print(f"Replay passed. {equal}/{n} equal rows and {diff} changed decisions.")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--replay", nargs=3, metavar=("FAMILY", "FIRST", "COUNT"))
    cli.add_argument("--example", action="store_true", help="Run the seven-bit counterexample")
    args = cli.parse_args()
    table = records()
    if args.example:
        example(table["prefix", 0, 16])
    if args.replay:
        fam, i, count = args.replay
        key = (fam, int(i), int(count))
        check(key in table, "Choose a row in results/coordinates.csv")
        replay(key, table[key])
