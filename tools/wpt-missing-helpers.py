#!/usr/bin/env python3
"""The helper files the checked-out tests load that the sparse checkout lacks.

    python3 tools/wpt-missing-helpers.py [checkout-dir]      (default: wpt/)

Reads every test page under the directories of tests/wpt/directories.txt and
tests/wpt/harness-directories.txt, resolves what its <script src>, <link href>,
<iframe src>, <img src> and CSS @import name, and prints the directories that
hold a file the suite has at this revision and the checkout does not, most
used first. Those belong in tests/wpt/helper-directories.txt, which
tools/wpt-fetch.sh checks out beside the test directories."""
import collections, os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WPT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "wpt")
LISTS = os.path.join(ROOT, "tests", "wpt")
NAMED = re.compile(r"""<(?:script|iframe|img|frame|embed|source|video|audio)\b[^>]*?\ssrc\s*=\s*["']?([^"'\s>]+)|<link\b[^>]*?\shref\s*=\s*["']?([^"'\s>]+)|@import\s+(?:url\()?["']?([^"')\s;]+)""", re.I)
SKIP = ("http:", "https:", "data:", "//", "about:", "blob:", "javascript:", "{", "$", "#", "mailto:")


def listed(name):
    with open(os.path.join(LISTS, name)) as file:
        return [line.strip() for line in file if line.strip() and not line.startswith("#")]


def main():
    known = set(subprocess.run(["git", "-C", WPT, "ls-tree", "-r", "--name-only", "HEAD"], capture_output=True, text=True, check=True).stdout.split("\n"))
    missing = collections.Counter()
    for directory in listed("directories.txt") + listed("harness-directories.txt"):
        top = os.path.join(WPT, directory)
        walk = [(os.path.dirname(top), [], [os.path.basename(top)])] if os.path.isfile(top) else os.walk(top)
        for folder, _, names in walk:
            for name in names:
                if not name.endswith((".html", ".htm", ".xht", ".xhtml", ".svg", ".js", ".css")):
                    continue
                try:
                    with open(os.path.join(folder, name), encoding="utf8", errors="replace") as file:
                        text = file.read()
                except OSError:
                    continue
                for match in NAMED.finditer(text):
                    path = (match.group(1) or match.group(2) or match.group(3)).split("?")[0].split("#")[0]
                    if not path or path.startswith(SKIP):
                        continue
                    target = os.path.normpath(os.path.join(WPT, path.lstrip("/")) if path.startswith("/") else os.path.join(folder, path))
                    relative = os.path.relpath(target, WPT)
                    if relative.startswith("..") or os.path.exists(target) or relative not in known:
                        continue
                    missing[os.path.dirname(relative)] += 1
    for directory, uses in missing.most_common():
        print(f"{uses}\t{directory}")


if __name__ == "__main__":
    main()
