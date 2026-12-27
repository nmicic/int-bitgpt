#!/usr/bin/env python3
"""T3 census generator: residual-gauge and sign-flip variants of alu_d32_s1337.h.

Usage: gen_gauge.py IN OUT (--identity | --transpose K | --signflip I)
  --identity     lossless round-trip (OUT must equal IN byte-for-byte; gated in run.sh)
  --transpose K  g4: swap residual coordinates K,K+1 (0 <= K <= 30) in every touching tensor
  --signflip I   g5: x_I -> -x_I conjugation, the recipe that WOULD be a symmetry were
                 layernorm mean-free (the designed negative; 0 <= I <= 31)

Conjugation map (orientation read from vendor bitgpt_model.h: bitlinear rows are
[out][in], row = wt + o*in; q/k/v and att live in head space, untouched):
  residual-space elementwise  : tok/sig/seg emb columns, ln1/ln2/lnf w and b
  read from residual (in-col) : qkv_w, fc1_w, head_w
  write to residual (out-row) : proj_w, fc2_w (whole rows), proj_b, fc2_b
  untouched                   : qkv_b (head space), fc1_b (hidden), all betas (per-tensor scalars)
Sign-flip differs in one place: ln w stays, ln b negates at I (mean-free-LN algebra).

Fail-closed: any parse/manifest/format/multiset/involution violation -> GENFAIL rc 2.
Deterministic: output depends only on (IN bytes, mode, index).
"""
import re
import sys

D = 32

# name -> (elem, count, kind, rows)   rows only meaningful for row-major kinds
MANIFEST = {
    "tok_emb": ("fixed_t", 544, "emb", 17),
    "sig_emb": ("fixed_t", 160, "emb", 5),
    "seg_emb": ("fixed_t", 160, "emb", 5),
    "lnf_w": ("fixed_t", 32, "lnw", 1),
    "lnf_b": ("fixed_t", 32, "lnb", 1),
    "head_w": ("int8_t", 544, "w_incol", 17),
}
for l in range(3):
    MANIFEST[f"ln1_w{l}"] = ("fixed_t", 32, "lnw", 1)
    MANIFEST[f"ln1_b{l}"] = ("fixed_t", 32, "lnb", 1)
    MANIFEST[f"ln2_w{l}"] = ("fixed_t", 32, "lnw", 1)
    MANIFEST[f"ln2_b{l}"] = ("fixed_t", 32, "lnb", 1)
    MANIFEST[f"qkv_w{l}"] = ("int8_t", 3072, "w_incol", 96)
    MANIFEST[f"qkv_b{l}"] = ("fixed_t", 96, "untouched", 1)
    MANIFEST[f"proj_w{l}"] = ("int8_t", 1024, "w_outrow", 32)
    MANIFEST[f"proj_b{l}"] = ("fixed_t", 32, "b_res", 1)
    MANIFEST[f"fc1_w{l}"] = ("int8_t", 4096, "w_incol", 128)
    MANIFEST[f"fc1_b{l}"] = ("fixed_t", 128, "untouched", 1)
    MANIFEST[f"fc2_w{l}"] = ("int8_t", 4096, "w_outrow", 32)
    MANIFEST[f"fc2_b{l}"] = ("fixed_t", 32, "b_res", 1)

DECL = re.compile(r"^static M_CONST (fixed_t|int8_t) (\w+)\[(\d+)\] = \{(.*)\};$")


def die(msg):
    print(f"GENFAIL: {msg}")
    sys.exit(2)


def parse(text):
    """-> (lines, arrays: name -> (lineno, elem, values))"""
    lines = text.split("\n")
    arrays = {}
    for ln, line in enumerate(lines):
        mt = DECL.match(line)
        if not mt:
            continue
        elem, name, count, body = mt.group(1), mt.group(2), int(mt.group(3)), mt.group(4)
        if name not in MANIFEST:
            die(f"unexpected weight array {name} (manifest is exhaustive for d32)")
        if name in arrays:
            die(f"duplicate array {name}")
        want_elem, want_count, _, _ = MANIFEST[name]
        if elem != want_elem or count != want_count:
            die(f"{name}: {elem}[{count}] != manifest {want_elem}[{want_count}]")
        vals = []
        for tok in body.split(","):
            if elem == "fixed_t":
                if not tok.endswith("LL"):
                    die(f"{name}: fixed_t literal without LL: {tok!r}")
                vals.append(int(tok[:-2]))
            else:
                vals.append(int(tok))
        if len(vals) != count:
            die(f"{name}: {len(vals)} values != declared {count}")
        arrays[name] = (ln, elem, vals)
    missing = set(MANIFEST) - set(arrays)
    if missing:
        die(f"manifest arrays missing from input: {sorted(missing)}")
    return lines, arrays


def emit_line(elem, name, vals):
    if elem == "fixed_t":
        body = ",".join(f"{v}LL" for v in vals)
    else:
        body = ",".join(str(v) for v in vals)
    return f"static M_CONST {elem} {name}[{len(vals)}] = {{{body}}};"


def transform(arrays, mode, idx):
    """-> new {name: values}; pure function of inputs."""
    out = {}
    for name, (_, _, vals) in arrays.items():
        _, count, kind, rows = MANIFEST[name]
        v = list(vals)
        if mode == "identity" or kind == "untouched":
            out[name] = v
            continue
        if mode == "transpose":
            k = idx
            if kind in ("emb", "w_incol"):          # last dim = residual/in, width D
                width = count // rows
                if kind == "w_incol":
                    width = D                       # in-cols are the residual coords
                    rows = count // D
                for r in range(rows):
                    b = r * width
                    v[b + k], v[b + k + 1] = v[b + k + 1], v[b + k]
            elif kind in ("lnw", "lnb", "b_res"):   # flat residual vector
                v[k], v[k + 1] = v[k + 1], v[k]
            elif kind == "w_outrow":                # swap whole rows k,k+1
                rl = count // rows
                a, b = k * rl, (k + 1) * rl
                v[a:a + rl], v[b:b + rl] = v[b:b + rl], v[a:a + rl]
            else:
                die(f"unhandled kind {kind}")
        elif mode == "signflip":
            i = idx
            if kind in ("emb", "w_incol"):          # negate column i
                width = D if kind == "w_incol" else count // rows
                nr = count // width
                for r in range(nr):
                    v[r * width + i] = -v[r * width + i]
            elif kind == "lnw":                     # LN weight unchanged (mean-free recipe)
                pass
            elif kind in ("lnb", "b_res"):          # negate entry i
                v[i] = -v[i]
            elif kind == "w_outrow":                # negate whole row i
                rl = count // rows
                for j in range(i * rl, (i + 1) * rl):
                    v[j] = -v[j]
            else:
                die(f"unhandled kind {kind}")
        else:
            die(f"unknown mode {mode}")
        out[name] = v
    return out


def main():
    if len(sys.argv) < 4:
        die("usage: gen_gauge.py IN OUT (--identity | --transpose K | --signflip I)")
    inp, outp, flag = sys.argv[1], sys.argv[2], sys.argv[3]
    if flag == "--identity":
        mode, idx = "identity", 0
    elif flag == "--transpose":
        mode, idx = "transpose", int(sys.argv[4])
        if not 0 <= idx <= D - 2:
            die(f"transpose index {idx} out of range 0..{D-2}")
    elif flag == "--signflip":
        mode, idx = "signflip", int(sys.argv[4])
        if not 0 <= idx <= D - 1:
            die(f"signflip index {idx} out of range 0..{D-1}")
    else:
        die(f"unknown flag {flag}")

    text = open(inp).read()
    if "#define M_D 32" not in text:
        die("input is not a d32 header (manifest is d32-specific)")
    lines, arrays = parse(text)

    # lossless-emit precheck on THIS exact input: every parsed line must re-emit byte-identical
    for name, (ln, elem, vals) in arrays.items():
        if emit_line(elem, name, vals) != lines[ln]:
            die(f"{name}: re-emit differs from source line (format drift) — refusing to transform")

    # int8 sanity: ternary as documented; negation-safe by construction
    for name, (_, elem, vals) in arrays.items():
        if elem == "int8_t" and not all(v in (-1, 0, 1) for v in vals):
            die(f"{name}: int8 weights not ternary")

    new = transform(arrays, mode, idx)

    # involution: applying the same transform to the result must give the original
    back_arrays = {n: (arrays[n][0], arrays[n][1], new[n]) for n in arrays}
    back = transform(back_arrays, mode, idx)
    for name in arrays:
        if back[name] != arrays[name][2]:
            die(f"{name}: transform is not an involution")

    # multiset invariants
    changed = 0
    for name in arrays:
        old, cur = arrays[name][2], new[name]
        changed += sum(1 for a, b in zip(old, cur) if a != b)
        if mode == "transpose" and sorted(old) != sorted(cur):
            die(f"{name}: transpose changed the value multiset")
        if mode == "signflip" and sorted(map(abs, old)) != sorted(map(abs, cur)):
            die(f"{name}: signflip changed the abs-value multiset")

    for name, (ln, elem, _) in arrays.items():
        lines[ln] = emit_line(elem, name, new[name])
    out_text = "\n".join(lines)
    if mode == "identity":
        if out_text != text:
            die("identity round-trip is not byte-identical")
    else:
        desc = f"transpose residual coords {idx},{idx+1}" if mode == "transpose" else f"sign-flip residual coord {idx}"
        out_text = (f"/* T3 gauge-census variant of alu_d32_s1337.h: {desc}; "
                    f"generated by gen_gauge.py (deterministic). */\n") + out_text
    with open(outp, "w") as f:
        f.write(out_text)
    print(f"GEN OK mode={mode} idx={idx} arrays={len(arrays)} entries_changed={changed}")


if __name__ == "__main__":
    main()
