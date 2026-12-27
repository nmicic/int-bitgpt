#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Nenad Mićić
"""Check relative Markdown links in Git or a standalone source archive.

An exported tree without .git uses the files present under the project root,
excluding generated files. In a checkout the Git index is the authority.

For each tracked ``.md`` file this resolves every inline link and every
reference definition whose target is not an absolute URL:

* the path must exist and must itself be tracked by git, so a link into a
  build directory, an ignored directory or a deleted file is a failure. A
  directory has no blob of its own, so it resolves when at least one tracked
  path lies under it: ``tools/`` passes, ``archive/`` and ``build/`` do not,
  however present they are on the machine running this;
* an ``#anchor`` must match a heading in the target file, computed the way
  GitHub computes heading slugs, including its duplicate numbering.

Fenced code blocks are skipped, so an example that contains link syntax is
not checked as a link. Absolute URLs, ``mailto:`` and protocol-relative
targets are left alone: this tool makes no network requests.

Usage:  python3 tools/check_links.py [--quiet]
Prints one LINKS= line and exits non-zero if any link is broken.
"""

import os
import re
import subprocess
import sys
import urllib.parse

if sys.version_info < (3, 10):
    sys.exit(f"Python 3.10 or newer is required, found {sys.version.split()[0]}. "
             "Pass PYTHON=<newer interpreter> to make.")

INLINE = re.compile(r"\[(?:[^\]\\]|\\.)*\]\(\s*<?([^)\s>]*)>?(?:\s+\"[^\"]*\")?\s*\)")
REFDEF = re.compile(r"^ {0,3}\[[^\]^][^\]]*\]:\s*<?([^\s>]+)>?", re.M)
FENCE = re.compile(r"^\s*(```|~~~)")
HEADING = re.compile(r"^(#{1,6})\s+(.*?)\s*#*\s*$")
EXTERNAL = re.compile(r"^(?:[a-zA-Z][a-zA-Z0-9+.-]*:|//)")


def repo_root():
    return os.path.dirname(os.path.dirname(os.path.realpath(__file__)))


def tracked_files(root):
    if not os.path.exists(os.path.join(root, ".git")):
        files = set()
        for folder, dirs, names in os.walk(root):
            dirs[:] = [d for d in dirs if d not in {"build", "archive", "__pycache__", ".git"}
                       and not d.endswith(".dSYM")]
            for name in names:
                if name != ".DS_Store" and not name.endswith(".o"):
                    files.add(os.path.relpath(os.path.join(folder, name), root))
        return files
    out = subprocess.run(["git", "ls-files", "-z"], cwd=root,
                         capture_output=True, text=True, check=True)
    return set(p for p in out.stdout.split("\0") if p)


def strip_fences(text):
    """Yield (line number, line) for every line outside a fenced code block."""
    inside = None
    for n, line in enumerate(text.split("\n"), 1):
        fence = FENCE.match(line)
        if fence:
            token = fence.group(1)
            if inside is None:
                inside = token
            elif inside == token:
                inside = None
            continue
        if inside is None:
            yield n, line


def slug(heading):
    """GitHub's heading slug: formatting removed, lowercased, spaces to hyphens."""
    text = re.sub(r"\[([^\]]*)\]\([^)]*\)", r"\1", heading)   # links to their text
    text = text.replace("`", "")
    text = re.sub(r"[*_~]", "", text)
    text = text.lower()
    out = []
    for ch in text:
        if ch.isalnum() or ch in "-_":
            out.append(ch)
        elif ch in " \t":
            out.append("-")
    return "".join(out)


def anchors_of(path):
    """Every anchor a markdown file offers, with GitHub's duplicate numbering."""
    try:
        text = open(path, encoding="utf-8").read()
    except OSError:
        return set()
    seen, anchors = {}, set()
    for _, line in strip_fences(text):
        head = HEADING.match(line)
        if not head:
            continue
        base = slug(head.group(2))
        if not base:
            continue
        count = seen.get(base, 0)
        seen[base] = count + 1
        anchors.add(base if count == 0 else "%s-%d" % (base, count))
    for name in re.findall(r"<a\s+[^>]*(?:name|id)=\"([^\"]+)\"", text):
        anchors.add(name)
    return anchors


def links_in(text):
    """Yield (line number, target) for every link target outside a code fence."""
    for n, line in strip_fences(text):
        for match in INLINE.finditer(line):
            yield n, match.group(1)
        for match in REFDEF.finditer(line):
            yield n, match.group(1)


def main(argv):
    quiet = "--quiet" in argv[1:]
    root = repo_root()
    tracked = tracked_files(root)
    docs = sorted(p for p in tracked if p.endswith(".md"))
    anchor_cache = {}
    checked = anchors_checked = 0
    broken = []

    for doc in docs:
        text = open(os.path.join(root, doc), encoding="utf-8").read()
        for line, raw in links_in(text):
            if not raw or EXTERNAL.match(raw):
                continue
            target = urllib.parse.unquote(raw)
            path, _, fragment = target.partition("#")
            where = "%s:%d" % (doc, line)
            if path:
                rel = os.path.normpath(os.path.join(os.path.dirname(doc), path))
                checked += 1
                if rel.startswith(".."):
                    broken.append("%s: %s leaves the repository" % (where, raw))
                    continue
                if not os.path.exists(os.path.join(root, rel)):
                    broken.append("%s: %s does not exist" % (where, raw))
                    continue
                if rel not in tracked:
                    if not os.path.isdir(os.path.join(root, rel)):
                        broken.append("%s: %s is not tracked by git" % (where, raw))
                        continue
                    # A directory is tracked only through its contents, so it
                    # resolves when at least one tracked path lies under it.
                    # An ignored directory that merely exists on this machine
                    # -- archive/, build/ -- does not.
                    prefix = "" if rel == "." else rel + "/"
                    if not any(p.startswith(prefix) for p in tracked):
                        broken.append("%s: %s directory has no tracked files"
                                      % (where, raw))
                        continue
            else:
                rel = doc
            if not fragment:
                continue
            anchors_checked += 1
            if not rel.endswith(".md"):
                broken.append("%s: %s anchors into a non-markdown file" % (where, raw))
                continue
            if rel not in anchor_cache:
                anchor_cache[rel] = anchors_of(os.path.join(root, rel))
            if fragment not in anchor_cache[rel]:
                broken.append("%s: %s has no such heading in %s" % (where, raw, rel))

    for line in broken:
        print("broken link: %s" % line, file=sys.stderr)
    verdict = "LINKS=%s files=%d links=%d anchors=%d broken=%d" % (
        "FAIL" if broken else "PASS", len(docs), checked, anchors_checked, len(broken))
    if broken or not quiet:
        print(verdict)
    return 1 if broken else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
