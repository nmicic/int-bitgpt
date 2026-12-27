# SPDX-License-Identifier: Apache-2.0
"""Verify the stored tables, optionally recomputing them from the GELU model."""

import argparse
import csv
import hashlib
import os
import re
import shlex
import subprocess as sp
import sys
import tempfile
from collections import Counter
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
MODEL = "18cb0b41c34465a8fbe30671a7907c4d006af1c58ae7bdd035a4758d2bf758b8"
BASE = "2029174846cf3fa4"  # verifier fingerprint of the unedited model
CONFIRM = ["seq", "tensor", "layer", "idx", "mask", "tag", "verdict", "rc", "fp"]
EDIT = re.compile(r"mutation: (\w+)\[(\d+)\]\[(\d+)\] (-?\d) -> (-?\d)")


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def load(path):
    with path.open(newline="") as src:
        return list(csv.DictReader(src))


def verify_singles():
    header = HEADER.read_bytes()
    require(hashlib.sha256(header).hexdigest() == MODEL, "Wrong model")
    domain = set()
    for name, layer, count, array in re.findall(
        r"int8_t (qkv_w|proj_w|fc1_w|fc2_w|head_w)(\d?)\[(\d+)\] = \{([^}]*)\}", header.decode()
    ):
        w = [int(x) for x in array.split(",")]
        require(len(w) == int(count) and set(w) <= {-1, 0, 1}, "Malformed ternary table")
        for idx, old in enumerate(w):
            domain.update((name, layer or "0", str(idx), str(v)) for v in (-1, 0, 1) if v != old)
    data = load(ROOT / "results/single.csv")
    require(len(domain) == len(data) == 74816, "Wrong single-transition count")
    for seq, r in enumerate(data):
        key = tuple(r[k] for k in ("tensor", "layer", "idx", "mask"))
        require(key in domain and r["seq"] == str(seq), f"Invalid or duplicate transition {seq}")
        domain.remove(key)
        require(
            (r["verdict"], r["rc"], r["tag"]) == ("CERT", "0", "s1"), f"Unexpected outcome {seq}"
        )
    print("All 74,816 single transitions accounted for. Recorded certificates only.")
    return data


def verify_confirm(singles):
    data = load(ROOT / "results/single-confirm.csv")
    require(
        len(data) == len(singles), f"Second run has {len(data):,} rows, expected {len(singles):,}"
    )
    seen = set()
    for seq, (r, s) in enumerate(zip(data, singles)):
        require(list(r) == CONFIRM and None not in r.values(), f"Second run: malformed row {seq}")
        require(
            all(r[k] == s[k] for k in CONFIRM[:6]),
            f"Second run: transition {seq} differs from single.csv",
        )
        require((r["verdict"], r["rc"]) == ("CERT", "0"), f"Second run: unexpected outcome {seq}")
        require(
            re.fullmatch(r"[0-9a-f]{16}", r["fp"]) and r["fp"] != BASE,
            f"Second run: invalid fingerprint {seq}",
        )
        require(r["fp"] not in seen, f"Second run: repeated fingerprint {seq}")
        seen.add(r["fp"])
    print("Second run: 74,816 fingerprints recorded, all distinct, all certified.")
    return [r["fp"] for r in data]


def verify_readout():
    data = load(ROOT / "results/readout.csv")
    screen = load(ROOT / "results/battery.csv")
    require(len(data) == len(screen) == 4096, "Wrong mask count")
    counts = Counter()
    for m, (r, b) in enumerate(zip(data, screen)):
        require(r["mask"] == str(m) and int(r["nmut"]) == m.bit_count(), f"Mask {m}")
        require(all(r[k] == b[k] for k in b), f"Screen mismatch {m}")
        n = int(r["wrong_decisions"])
        d = int(r["changed_logit_rows"])
        require(0 <= n <= d <= 121508 and (d > 0) == (m > 0), f"Logit totals {m}")
        require(
            r["verdict"] == ("NOCERT" if n else "CERT") and r["rc"] == str(int(n > 0)),
            f"Wrong verdict {m}",
        )
        case = int(r["fail_case"])
        require(
            -1 <= case < 240 and r["silent"] == str(int(case == -1)), f"Invalid battery case {m}"
        )
        require(case < 0 or n > 0, f"Battery failure on certified mask {m}")
        expected = (
            ("-", "-1")
            if case < 0
            else (
                ("and", "or", "xor", "add", "sub")[(case // 16) % 5],
                str((8, 16, 32)[case // 80]),
            )
        )
        require((r["fail_op"], r["fail_width"]) == expected, f"Wrong case identity {m}")
        if n:
            counts[m.bit_count(), case == -1] += 1
    require(
        sum(counts.values()) == 2886
        and min(k for k, _ in counts) == 4
        and counts[4, True] == 17
        and counts[4, False] == 1
        and sum(n for (_, miss), n in counts.items() if miss) == 167,
        "Unexpected classification totals",
    )
    require((counts[5, True], counts[5, False]) == (150, 208), "Five-edit count")
    require(
        (data[77]["wrong_decisions"], data[77]["fail_case"]) == ("1", "-1"),
        "Mask 77 is not the documented counterexample",
    )
    print("4,096 masks. 1,210 certificates including baseline. 167/2,886 failures missed.")
    print("Minimum in this set is four edits. The screen missed 17 of 18 at that size.")
    return data


def battery_table():
    records = load(ROOT / "results/batteries.csv")
    require(len(records) == 129, "Expected the original battery and 128 further batteries")
    table = []
    for i, r in enumerate(records):
        require(int(r["batch"]) == i, f"Battery order at {i}")
        total, small, example = (
            int(r[k]) for k in ("missed_of_2886", "missed_of_18", "missed_mask_77")
        )
        require(
            0 <= example <= 1 and example <= small <= 18 and small <= total <= 2886,
            f"Invalid miss counts in battery {i}",
        )
        table.append((total, small, example))
    require(table[0] == (167, 17, 1), "Original battery mismatch")
    others = table[1:]
    require(
        tuple(map(sum, zip(*others))) == (22563, 2087, 126)
        and sum(s == 17 for _, s, _ in others) == 109,
        "Follow-up results changed",
    )
    return table


def replay_batteries(folder, data, table):
    exe = folder / "repeat"
    compile_to("replay/readout.c", exe)
    batches = sp.check_output([exe, "--repeat"], text=True).splitlines()
    compile_to("readout/example.c", exe)
    control = sp.check_output([exe, "--repeat"], text=True).splitlines()
    require(len(batches) == len(control) == len(table), "Incomplete battery replay")
    failed = {i for i, r in enumerate(data) if int(r["wrong_decisions"])}
    small = {i for i in failed if i.bit_count() == 4}
    for batch, line in enumerate(batches):
        cases = list(map(int, line.split(",")))
        require(len(cases) == 4096 and all(-1 <= c < 240 for c in cases), f"Invalid batch {batch}")
        if batch == 0:
            require(cases == [int(r["fail_case"]) for r in data], "Original screen mismatch")
        require(cases[77] == int(control[batch]), f"Autonomous mismatch in batch {batch}")
        caught = {m for m, c in enumerate(cases) if c >= 0}
        require(caught <= failed, f"False positive in battery {batch}")
        observed = (len(failed - caught), len(small - caught), int(77 not in caught))
        require(observed == table[batch], f"Battery {batch} mismatch")
    print("All 129 batteries reproduced. Of the 128 new ones, 126 missed mask 77.")


def compile_to(source, dest):
    sp.run(
        [*CC, "-O2", "-fwrapv", "-I", ROOT.parent, "-I", REPO / "include", source, "-o", dest],
        cwd=ROOT,
        check=True,
    )


def replay_singles(folder, data, fingerprints, selection):
    exe = folder / "single"
    compile_to("single/bitgpt_verify.c", exe)
    indices = range(len(data)) if selection == "all" else [int(selection)]
    for i in indices:
        require(0 <= i < len(data), "Invalid sequence number")
        args = [data[i][k] for k in ("tensor", "layer", "idx", "mask")]
        p = sp.run([exe, "--set", *args], capture_output=True, text=True, check=False)
        lines = p.stdout.splitlines()
        require(
            p.returncode == 0
            and lines
            and lines[-1] == "CERTIFICATE: all selected ops proven exact"
            and sum(" -> PROVEN for every width" in x for x in lines) == 5,
            f"Verification failed at {i}",
        )
        edits = [EDIT.fullmatch(x) for x in lines if x.startswith("mutation: ")]
        require(
            len(edits) == 1 and edits[0] and edits[0].group(1, 2, 3, 5) == tuple(args),
            f"Verifier applied a different edit at {i}",
        )
        printed = re.findall(r"^model fingerprint ([0-9a-f]{16}) .* \| MUTATED$", p.stdout, re.M)
        require(
            printed == [fingerprints[i]],
            f"Fingerprint mismatch at {i}: printed {', '.join(printed) or 'none'},"
            f" recorded {fingerprints[i]}",
        )
        print(f"Verified single transition {i}, fingerprint matches the recorded run", flush=True)


def replay_readout(folder, data):
    exe = folder / "readout"
    compile_to("replay/readout.c", exe)
    output = folder / "replay.csv"
    with output.open("w") as stream:
        sp.run([exe], stdout=stream, check=True)
    actual = load(output)
    require(len(actual) == 4096, "Incomplete replay")
    for i, (r, a) in enumerate(zip(data, actual)):
        require(
            all(
                r[k] == a[k] for k in ("mask", "wrong_decisions", "changed_logit_rows", "fail_case")
            ),
            f"Replay mismatch at {i}",
        )
    print(
        "All 4,096 masks reproduced, including changed rows, incorrect bits and first failed cases."
    )


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--readout", action="store_true", help="Recompute all 4,096 masks")
    cli.add_argument(
        "--single",
        metavar="SEQ",
        help="Replay one single edit by sequence number, or all (very slow)",
    )
    cli.add_argument(
        "--example", action="store_true", help="Run the 240 cases and the extra counterexample"
    )
    cli.add_argument(
        "--repeat", action="store_true", help="Repeat the original battery and 128 more"
    )
    args = cli.parse_args()
    singles = verify_singles()
    fingerprints = verify_confirm(singles)
    readout = verify_readout()
    batteries = battery_table()
    with tempfile.TemporaryDirectory() as td:
        folder = Path(td)
        if args.example:
            compile_to("readout/example.c", folder / "example")
            sp.run([folder / "example"], check=True)
        if args.single is not None:
            replay_singles(folder, singles, fingerprints, args.single)
        if args.readout:
            replay_readout(folder, readout)
        if args.repeat:
            replay_batteries(folder, readout, batteries)
