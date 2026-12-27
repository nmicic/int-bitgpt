#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Prove that f2_gate.py's assertion gates refuse forged evidence.

Development-only.  Nothing here touches the tracked tree or the real evidence.
The script adds a detached git worktree below build/development/f2-tamper,
copies the selected arm's evidence directory into it, and runs that arm's
check there against one control and a set of forgeries.  Each forgery is a
way an earlier version of the gate could be passed without re-running the
producer:

  forged_commit     evidence re-labelled with another commit id
  forged_input      an RTL regression committed, with the evidence's
                    source_commit and input hash rewritten to match it
  forged_tool       the evidence nominating /bin/ls as the place-and-route tool
  forged_route      a route report edited to a smaller cell count, with the
                    recorded artifact hash updated to match
  forged_synthesis  both probe-synthesis netlists losing one LUT4, with the
                    recorded artifact hashes updated to match
  forged_model_end  (iCE40 arm only) the MODEL_END arm's seed-1 route report
                    edited to a smaller cell count, with the artifact hash and
                    the recorded arm updated to match
  forged_parity     (engine arm only) the simulation log's F<n>_PARITY line
                    and the recorded parity rewritten to claim more vectors,
                    with the log's hashes updated to match
  forged_vectors    (engine arm only) one expectation in the produced vector
                    file changed, with its artifact hash and the recorded
                    digest updated to match
  forged_image      (engine arm only) one byte of the packed image changed,
                    with its artifact hash and the recorded image digest
                    updated to match, so only the tracked identity refuses it
  forged_transcript (engine arm only) one expected reply byte in the produced
                    protocol transcript changed, with its artifact hash and
                    the recorded digest updated to match
  forged_cycles     (engine arm only) the protocol pass line moving the
                    eight-token run's latency window by one cycle, with the
                    log's hashes and the recorded spans updated to match
  forged_protocol_parity
                    (engine arm only) the protocol pass line claiming one more
                    case, with the log's hashes, the recorded counts and the
                    recorded line all rewritten to agree
  forged_frame_parity
                    (engine arm only) the transport testbench's pass line
                    claiming one more case, with the log's hashes, the
                    recorded counts and the recorded line all rewritten to
                    agree

`f2_tamper.py` (or `f2_tamper.py f2`) exercises the iCE40 arm and prints
F2_TAMPER=...; `f2_tamper.py ecp5` exercises the ECP5 arm and prints
F2_ECP5_TAMPER=...; `f2_tamper.py f6` exercises the engine arm
(F6_PROTOCOL.md) and prints F6_TAMPER=....  The control must print the arm's
PASS line and every forgery must print its FAIL line.

BITGPT_ALLOW_UNPINNED_TOOLS, f2_gate.py's producer-only opt-out from the
pinned tool versions, is refused here, and so is an evidence record a producer
marked as made under it: this harness drives the assertion gate, and the gate
never runs with unpinned tools.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[3]
TAMPER = ROOT / "build/development/f2-tamper"
WORKTREE = TAMPER / "worktree"
GATE = "ports/fpga/tools/f2_gate.py"
# f2_gate.py's producer-only opt-out from the pinned tool versions, named here
# because the gate is run as a program rather than imported.  A tamper run
# drives the assertion gate, which refuses the variable, so the harness says
# so itself instead of reporting a failed control case.
UNPINNED_TOOLS_ENV = "BITGPT_ALLOW_UNPINNED_TOOLS"
# The fields f2_gate.py's producers add to a record made after waiving a
# version pin.  The harness copies the arm's real record into the worktree and
# expects the control case to pass, so a record marked this way is refused
# here too, on the record alone and whatever the environment now says.
UNPINNED_RECORD_KEYS = ("tools_unpinned", "unpinned_tools", "unpinned_reported")
REGRESSION_TARGET = "ports/fpga/rtl/bitgpt_ternary_accumulator.sv"

# What differs between the arms: where the evidence lives, which action checks
# it, which lines it prints, which tool to substitute, and which artifacts the
# route and synthesis forgeries edit.
ARMS = {
    "f2": {
        "build": "build/development/f2",
        "action": "check",
        "gate": "F2_GATE",
        "tamper": "F2_TAMPER",
        "tool": "nextpnr-ice40",
        "route_report": "route-seed1-a.json",
        "route_cell": "ICESTORM_LC",
        "route_path": ("routes", "seed1-a", "lc"),
        "netlists": ("full-run1.json", "full-run2.json"),
        "netlist_top": "bitgpt_f2_fit_top",
        "netlist_cell": "SB_LUT4",
        "netlist_path": ("full_synthesis", "lut4"),
    },
    "ecp5": {
        "build": "build/development/f2-ecp5",
        "action": "check-ecp5",
        "gate": "F2_ECP5_GATE",
        "tamper": "F2_ECP5_TAMPER",
        "tool": "nextpnr-ecp5",
        "route_report": "route-probe-seed1-a.json",
        "route_cell": "TRELLIS_COMB",
        "route_path": ("routes", "probe-seed1-a", "comb"),
        "netlists": ("probe-run1.json", "probe-run2.json"),
        "netlist_top": "bitgpt_f2_icepi_top",
        "netlist_cell": "LUT4",
        "netlist_path": ("synthesis", "probe", "lut4"),
    },
    "f6": {
        "build": "build/development/f6",
        "action": "check-f6",
        "gate": "F6_GATE",
        "tamper": "F6_TAMPER",
        "tool": "nextpnr-ecp5",
        "route_report": "route-seed1-a.json",
        "route_cell": "TRELLIS_COMB",
        "route_path": ("routes", "seed1-a", "comb"),
        "netlists": ("engine-run1.json", "engine-run2.json"),
        "netlist_top": "bitgpt_protocol_icepi_top",
        "vectors": "engine_vectors.txt",
        "protocol_vectors": "protocol_vectors.txt",
        "protocol_log": "verilator-protocol.log",
        "frame_log": "verilator-frame.log",
        "netlist_cell": "LUT4",
        "netlist_path": ("synthesis", "engine", "lut4"),
    },
}


def git(*args: str, cwd: Path = ROOT) -> str:
    result = subprocess.run(
        ["git", "-c", "commit.gpgsign=false", *args], cwd=cwd, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
    if result.returncode:
        raise RuntimeError(f"git {' '.join(args)} failed: {result.stderr.strip()}")
    return result.stdout.strip()


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def set_path(mapping: dict, path: tuple[str, ...], value) -> None:
    for key in path[:-1]:
        mapping = mapping[key]
    mapping[path[-1]] = value


class Arm:
    def __init__(self, name: str) -> None:
        self.name = name
        self.config = ARMS[name]
        self.build = ROOT / self.config["build"]
        self.evidence_copy = WORKTREE / self.config["build"]

    def run_gate(self) -> tuple[int, str]:
        result = subprocess.run(
            [sys.executable, str(WORKTREE / GATE), self.config["action"]],
            cwd=WORKTREE, text=True, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, check=False)
        lines = result.stdout.strip().splitlines()
        return result.returncode, lines[-1] if lines else ""

    def reset_worktree(self, head: str) -> None:
        git("checkout", "--quiet", "--detach", head, cwd=WORKTREE)
        if self.evidence_copy.exists():
            shutil.rmtree(self.evidence_copy)
        shutil.copytree(self.build, self.evidence_copy)

    def load_evidence(self) -> dict:
        return json.loads((self.evidence_copy / "evidence.json").read_text("utf-8"))

    def save_evidence(self, evidence: dict) -> None:
        (self.evidence_copy / "evidence.json").write_text(
            json.dumps(evidence, indent=2, sort_keys=True) + "\n", "utf-8")

    def output_key(self, name: str) -> str:
        return f"{self.config['build']}/{name}"

    # ---- forgeries -----------------------------------------------------
    def forge_commit(self) -> None:
        evidence = self.load_evidence()
        evidence["source_commit"] = "0" * 40
        self.save_evidence(evidence)

    def forge_input(self) -> None:
        """Commit an RTL change in the worktree and re-label the evidence with
        the new commit and the new input hash.  The gate's own
        PINNED_INPUT_HASHES table still names the reviewed content, so this
        must fail there."""
        target = WORKTREE / REGRESSION_TARGET
        with target.open("a", encoding="utf-8") as stream:
            stream.write("// tampered: an unreviewed change to a pinned input\n")
        git("commit", "--quiet", "--all", "--no-verify",
            "-m", "tamper: unreviewed change to a pinned input", cwd=WORKTREE)
        evidence = self.load_evidence()
        evidence["source_commit"] = git("rev-parse", "HEAD", cwd=WORKTREE)
        evidence["inputs"][REGRESSION_TARGET] = sha256(target)
        self.save_evidence(evidence)

    def forge_tool(self) -> None:
        evidence = self.load_evidence()
        substitute = Path("/bin/ls")
        tool = self.config["tool"]
        evidence["tools"][tool] = {
            "path": str(substitute),
            "sha256": sha256(substitute),
            "version": evidence["tools"][tool]["version"],
        }
        self.save_evidence(evidence)

    def forge_route(self) -> None:
        report_path = self.evidence_copy / self.config["route_report"]
        report = json.loads(report_path.read_text("utf-8"))
        report["utilization"][self.config["route_cell"]]["used"] = 7
        report_path.write_text(json.dumps(report, indent=2) + "\n", "utf-8")
        evidence = self.load_evidence()
        evidence["outputs"][self.output_key(self.config["route_report"])] = \
            sha256(report_path)
        set_path(evidence, self.config["route_path"], 7)
        self.save_evidence(evidence)

    def forge_synthesis(self) -> None:
        evidence = self.load_evidence()
        for name in self.config["netlists"]:
            path = self.evidence_copy / name
            design = json.loads(path.read_text("utf-8"))
            cells = design["modules"][self.config["netlist_top"]]["cells"]
            victim = next(cell_name for cell_name, cell in cells.items()
                          if cell["type"] == self.config["netlist_cell"])
            del cells[victim]
            path.write_text(json.dumps(design), "utf-8")
            evidence["outputs"][self.output_key(name)] = sha256(path)
        netlist_path = self.config["netlist_path"]
        mapping = evidence
        for key in netlist_path[:-1]:
            mapping = mapping[key]
        mapping[netlist_path[-1]] -= 1
        self.save_evidence(evidence)

    def forge_model_end(self) -> None:
        report_path = self.evidence_copy / "route-model-end-seed1.json"
        report = json.loads(report_path.read_text("utf-8"))
        report["utilization"]["ICESTORM_LC"]["used"] = 7
        report_path.write_text(json.dumps(report, indent=2) + "\n", "utf-8")
        evidence = self.load_evidence()
        evidence["outputs"][self.output_key("route-model-end-seed1.json")] = \
            sha256(report_path)
        evidence["model_end"]["routes"]["seed1"]["lc"] = 7
        self.save_evidence(evidence)

    def forge_parity(self) -> None:
        """Rewrite the engine pass line to claim one more vector, consistently:
        the log, its two recorded hashes and the recorded parity all agree,
        so only the pinned count can refuse it."""
        tag = self.config["gate"].split("_")[0]
        log_path = self.evidence_copy / "verilator-smoke.log"
        text = log_path.read_text("utf-8")
        evidence = self.load_evidence()
        claimed = evidence["parity"]["vectors"]
        if f"{tag}_PARITY=PASS vectors={claimed} " not in text:
            raise RuntimeError(f"smoke log has no {tag}_PARITY line to forge")
        text = text.replace(f"{tag}_PARITY=PASS vectors={claimed} ",
                            f"{tag}_PARITY=PASS vectors={claimed + 1} ", 1)
        log_path.write_text(text, "utf-8")
        digest = sha256(log_path)
        evidence["outputs"][self.output_key("verilator-smoke.log")] = digest
        for record in evidence["commands"]:
            if record["label"] == "verilator-smoke":
                record["log_sha256"] = digest
        evidence["parity"]["vectors"] = claimed + 1
        evidence["parity_line"] = next(
            line for line in text.splitlines()
            if line.startswith(f"{tag}_PARITY="))
        self.save_evidence(evidence)

    def forge_vectors(self) -> None:
        """Change one expected LayerNorm output word in the vector file and
        re-record its digest, as a producer with a regressed oracle header
        would; the pinned vector digest must refuse it."""
        path = self.evidence_copy / self.config["vectors"]
        lines = path.read_text("utf-8").split("\n")
        for index, line in enumerate(lines):
            if line.startswith("ln "):
                head, tail = line.split(" out:", 1)
                first, rest = tail.split(",", 1)
                flipped = first[:-1] + ("0" if first[-1] != "0" else "1")
                lines[index] = f"{head} out:{flipped},{rest}"
                break
        else:
            raise RuntimeError("vector file has no ln vector")
        path.write_text("\n".join(lines), "utf-8")
        evidence = self.load_evidence()
        evidence["outputs"][self.output_key(self.config["vectors"])] = sha256(path)
        evidence["vectors_sha256"] = sha256(path)
        self.save_evidence(evidence)

    def forge_image(self) -> None:
        """Flip one bit of the packed image's first payload word and re-record
        its digest everywhere the evidence carries it; the tracked identity
        (image_identity.json, pinned in the gate) must refuse it."""
        path = self.evidence_copy / "image" / "model_image.bin"
        data = bytearray(path.read_bytes())
        data[448] ^= 0x01
        path.write_bytes(bytes(data))
        evidence = self.load_evidence()
        evidence["outputs"][self.output_key("image/model_image.bin")] = sha256(path)
        evidence["image_sha256"] = sha256(path)
        self.save_evidence(evidence)

    def forge_transcript(self) -> None:
        """Change one expected reply byte in the produced transcript and
        re-record its digest, as a producer with a regressed reply model
        would; the pinned transcript digest must refuse it."""
        path = self.evidence_copy / self.config["protocol_vectors"]
        lines = path.read_text("utf-8").split("\n")
        for index, line in enumerate(lines):
            if not line.startswith("rx "):
                continue
            tokens = line.split()
            # the first fully known reply byte of a reply that has one
            victim = next((position for position, token in enumerate(tokens)
                           if position and len(token) == 2 and all(
                               char in "0123456789abcdef" for char in token)),
                          None)
            if victim is None:
                continue
            token = tokens[victim]
            tokens[victim] = token[0] + ("0" if token[1] != "0" else "1")
            lines[index] = " ".join(tokens)
            break
        else:
            raise RuntimeError("transcript has no reply byte to forge")
        path.write_text("\n".join(lines), "utf-8")
        evidence = self.load_evidence()
        digest = sha256(path)
        evidence["outputs"][
            self.output_key(self.config["protocol_vectors"])] = digest
        evidence["protocol_vectors_sha256"] = digest
        self.save_evidence(evidence)

    def rewrite_protocol_line(self, key: str, was: str, now: str,
                              record: tuple[str, ...], value) -> None:
        """Rewrite one field of the protocol pass line consistently: the log,
        its two recorded hashes, the recorded number and the recorded line all
        agree afterwards, so only a pin in the gate can refuse it."""
        tag = self.config["gate"].split("_")[0]
        name = self.config["protocol_log"]
        log_path = self.evidence_copy / name
        lines = log_path.read_text("utf-8").splitlines(keepends=True)
        field = f"{key}={was} "
        for index, line in enumerate(lines):
            if line.startswith(f"{tag}_PROTOCOL=PASS") and field in line:
                lines[index] = line.replace(field, f"{key}={now} ", 1)
                break
        else:
            raise RuntimeError(f"protocol log has no {key} field to forge")
        text = "".join(lines)
        log_path.write_text(text, "utf-8")
        digest = sha256(log_path)
        evidence = self.load_evidence()
        evidence["outputs"][self.output_key(name)] = digest
        for command in evidence["commands"]:
            if command["label"] == name[:-len(".log")]:
                command["log_sha256"] = digest
        set_path(evidence, record, value)
        evidence["protocol_line"] = next(
            line for line in text.splitlines()
            if line.startswith(f"{tag}_PROTOCOL="))
        self.save_evidence(evidence)

    def forge_cycles(self) -> None:
        """Claim the eight-token run answered a cycle later than it did."""
        low, high = self.load_evidence()["protocol_spans_cycles"]["run_w8"]
        self.rewrite_protocol_line(
            "run_w8", f"{low}-{high}", f"{low + 1}-{high + 1}",
            ("protocol_spans_cycles", "run_w8"), [low + 1, high + 1])

    def forge_protocol_parity(self) -> None:
        """Claim the device answered one more case than the transcript has."""
        cases = self.load_evidence()["protocol"]["cases"]
        self.rewrite_protocol_line("cases", str(cases), str(cases + 1),
                                   ("protocol", "cases"), cases + 1)

    def rewrite_frame_line(self, key: str, was: str, now: str,
                           record: tuple[str, ...], value) -> None:
        """The frame twin of rewrite_protocol_line: the transport log, its two
        recorded hashes, the recorded number and the recorded line all agree
        afterwards, so only the frame pin in the gate can refuse it."""
        tag = self.config["gate"].split("_")[0]
        name = self.config["frame_log"]
        log_path = self.evidence_copy / name
        lines = log_path.read_text("utf-8").splitlines(keepends=True)
        field = f"{key}={was} "
        for index, line in enumerate(lines):
            if line.startswith(f"{tag}_FRAME=PASS") and field in line:
                lines[index] = line.replace(field, f"{key}={now} ", 1)
                break
        else:
            raise RuntimeError(f"frame log has no {key} field to forge")
        text = "".join(lines)
        log_path.write_text(text, "utf-8")
        digest = sha256(log_path)
        evidence = self.load_evidence()
        evidence["outputs"][self.output_key(name)] = digest
        for command in evidence["commands"]:
            if command["label"] == name[:-len(".log")]:
                command["log_sha256"] = digest
        set_path(evidence, record, value)
        evidence["frame_line"] = next(
            line for line in text.splitlines()
            if line.startswith(f"{tag}_FRAME="))
        self.save_evidence(evidence)

    def forge_frame_parity(self) -> None:
        """Claim the transport testbench ran one more case than it did."""
        cases = self.load_evidence()["frame"]["cases"]
        self.rewrite_frame_line("cases", str(cases), str(cases + 1),
                                ("frame", "cases"), cases + 1)

    def forgeries(self) -> tuple[tuple[str, object], ...]:
        cases = [
            ("forged_commit", self.forge_commit),
            ("forged_input", self.forge_input),
            ("forged_tool", self.forge_tool),
            ("forged_route", self.forge_route),
            ("forged_synthesis", self.forge_synthesis),
        ]
        if self.name == "f2":
            cases.append(("forged_model_end", self.forge_model_end))
        if self.name == "f6":
            cases.append(("forged_parity", self.forge_parity))
            cases.append(("forged_vectors", self.forge_vectors))
            cases.append(("forged_image", self.forge_image))
            cases.append(("forged_transcript", self.forge_transcript))
            cases.append(("forged_cycles", self.forge_cycles))
            cases.append(("forged_protocol_parity",
                          self.forge_protocol_parity))
            cases.append(("forged_frame_parity", self.forge_frame_parity))
        return tuple(cases)


def main() -> int:
    name = sys.argv[1] if len(sys.argv) > 1 else "f2"
    if name not in ARMS or len(sys.argv) > 2:
        print("usage: f2_tamper.py [f2|ecp5|f6]", file=sys.stderr)
        return 2
    arm = Arm(name)
    gate_line = arm.config["gate"]
    tamper_line = arm.config["tamper"]
    if os.environ.get(UNPINNED_TOOLS_ENV, "").strip() not in ("", "0"):
        print(f"{tamper_line}=FAIL error={UNPINNED_TOOLS_ENV} is set, and the "
              f"assertion gate this harness drives never runs with unpinned "
              f"tools; unset it and produce the evidence on the pinned "
              f"toolchain (ports/fpga/EVIDENCE.md)", file=sys.stderr)
        return 1
    if not (arm.build / "evidence.json").is_file():
        print(f"{tamper_line}=FAIL error=no evidence; run the producer first",
              file=sys.stderr)
        return 1
    record = json.loads((arm.build / "evidence.json").read_text("utf-8"))
    marked = [key for key in UNPINNED_RECORD_KEYS if key in record]
    if marked:
        print(f"{tamper_line}=FAIL error=the evidence is marked {marked[0]}: "
              f"it was produced with unpinned tools, and the assertion gate "
              f"this harness drives publishes pinned numbers only; re-run the "
              f"producer on the pinned toolchain (ports/fpga/EVIDENCE.md)",
              file=sys.stderr)
        return 1
    head = git("rev-parse", "HEAD")
    if WORKTREE.exists():
        git("worktree", "remove", "--force", str(WORKTREE))
    git("worktree", "prune")
    TAMPER.mkdir(parents=True, exist_ok=True)
    git("worktree", "add", "--quiet", "--detach", str(WORKTREE), head)
    results: dict[str, str] = {}
    forgeries = arm.forgeries()
    try:
        arm.reset_worktree(head)
        code, line = arm.run_gate()
        results["control"] = "PASS" if code == 0 and \
            line.startswith(f"{gate_line}=PASS") else "FAIL"
        print(f"{tamper_line}_CASE name=control exit={code} line={line}")
        for case, forge in forgeries:
            arm.reset_worktree(head)
            forge()
            code, line = arm.run_gate()
            refused = code != 0 and line.startswith(f"{gate_line}=FAIL")
            results[case] = "FAIL" if refused else "PASS"
            print(f"{tamper_line}_CASE name={case} exit={code} line={line}")
    finally:
        git("worktree", "remove", "--force", str(WORKTREE))
        git("worktree", "prune")
    verdict = results.get("control") == "PASS" and all(
        results.get(case) == "FAIL" for case, _ in forgeries)
    summary = " ".join(f"{case}={result}" for case, result in results.items())
    print(f"{tamper_line}={'PASS' if verdict else 'FAIL'} {summary}")
    return 0 if verdict else 1


if __name__ == "__main__":
    raise SystemExit(main())
