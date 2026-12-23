#!/usr/bin/env python3
"""Where Sashfold stands against Chrome, Firefox and Safari.

    python3 tools/browser-standing.py [--areas N] [--leads N] [--speed] [--json FILE]

The web-platform-tests: the same tests for every browser, from wpt.fyi. Chrome
and Firefox at the very revision Sashfold is scored at (tests/wpt/REVISION),
Safari from its latest run, which is of another revision and is said so.
Sashfold's side is the committed lists, tests/wpt/passing.txt,
tests/wpt/harness-passing/ and tests/wpt/aam-passing.txt (the tests that
read the browser through the accessibility API), so nothing is run here. A test counts when it
is in the directories Sashfold runs and both Chrome and Firefox have a result.

After the totals come the areas furthest behind, a table for each suite. An
area that is among the furthest behind in one suite is listed in the other
table as well, when it has tests there. Then every area with its two suites
side by side, pictures and scripted, one area to a line.

Copies of a test for a worker (.any.worker.html and its like) are left out:
Sashfold's runner does not run them, which says nothing of whether they would
pass. How many were left out is printed.

--leads lists the single files where Chrome passes the most and Sashfold
passes nothing: often one missing thing apiece.

--speed times a few small programs in Sashfold's engine and in Node, which is
Chrome's (V8), one after the other. SASHFOLD_BUILD names the build (build-gcc).

Runs are kept in ${XDG_CACHE_HOME:-~/.cache}/sashfold-standing by run id."""
import argparse
import collections
import gzip
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
LISTS = ROOT / "tests" / "wpt"
CACHE = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "sashfold-standing"
WORKER_COPY = re.compile(r"(\.any\.(worker|sharedworker|serviceworker)[-\w]*|\.any\.(shadowrealm|worker-module|serviceworker-module|sharedworker-module)[-\w]*|\.worker)\.html$")
API = "https://wpt.fyi/api/runs"


def fetch(url):
    with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "wpt-comparison"}), timeout=120) as answer:
        return answer.read()


def results(run):
    CACHE.mkdir(parents=True, exist_ok=True)
    kept = CACHE / f"{run['id']}.json"
    if not kept.exists():
        raw = fetch(run["results_url"])
        text = gzip.decompress(raw) if raw[:2] == b"\x1f\x8b" else raw
        json.loads(text)
        part = kept.with_suffix(".part")
        part.write_bytes(text)
        part.replace(kept)
    return json.loads(kept.read_text())


def lines(name):
    # (A subtest's name may hold any byte: read as bytes, split at line ends.)
    return [line for line in (LISTS / name).read_bytes().split(b"\n") if line.strip() and not line.startswith(b"#")]


def harness_lines():
    # The scripted baseline, a folder of lists: a test's path on a line of its
    # own, then its passing subtests, each after a tab. Given back as the
    # path, a tab and the subtest, one line each.
    found = []
    for path in sorted((LISTS / "harness-passing").rglob("*.txt")):
        test = None
        for line in path.read_bytes().split(b"\n"):
            if not line.strip() or line.startswith(b"#"):
                continue
            if not line.startswith(b"\t"):
                test = line
            elif test is not None:
                found.append(test + line)
    return found


def area_of(path):
    parts = path.split("/")
    return "/".join(parts[:2]) if parts[0] in ("css", "html") and len(parts) > 2 else parts[0]


def percent(part, whole):
    return f"{100 * part / whole:.1f}%" if whole else "-"


def table(rows, header):
    widths = [max(len(str(row[i])) for row in [header, *rows]) for i in range(len(header))]
    for row in [header, ["-" * w for w in widths], *rows]:
        print("  " + "  ".join(str(cell).ljust(w) if i == 0 else str(cell).rjust(w) for i, (cell, w) in enumerate(zip(row, widths))))


def side_by_side(summary, who, rate):
    """Every area on one line: its pictures and its scripted assertions."""
    (_, picture_total, picture_passed, _), (_, scripted_total, scripted_passed, _) = summary
    known = sorted({area for t in (picture_total, scripted_total) for area in t if isinstance(area, str) and area})
    cells = lambda t, p, area: [rate(t, p, area, name) if t[area] else "-" for name in who]
    rows = [[area, *cells(picture_total, picture_passed, area), *cells(scripted_total, scripted_passed, area)] for area in known]
    rows.append(["all areas", *cells(picture_total, picture_passed, ""), *cells(scripted_total, scripted_passed, "")])
    header = ["area", *who, *who]
    widths = [max(len(str(row[i])) for row in [header, *rows]) for i in range(len(header))]
    block = sum(widths[1:1 + len(who)]) + 2 * (len(who) - 1)
    print("\nEvery area, both suites (\"-\": the area has no tests of that kind)")
    print("  " + " " * widths[0] + "  " + "pictures".center(block, "-") + "  " + "scripted".center(block, "-"))
    line = lambda row: print("  " + "  ".join(str(cell).ljust(w) if i == 0 else str(cell).rjust(w) for i, (cell, w) in enumerate(zip(row, widths))))
    line(header)
    line(["-" * w for w in widths])
    for row in rows[:-1]:
        line(row)
    line(["-" * w for w in widths])
    line(rows[-1])


def compare(areas, leads):
    revision = next(line.decode().strip() for line in lines("REVISION"))
    runs = {run["browser_name"]: run for run in reversed(json.loads(fetch(f"{API}?sha={revision[:10]}&label=master")))}
    for wanted in ("chrome", "firefox"):
        if wanted not in runs:
            sys.exit(f"wpt.fyi has no {wanted} run at {revision[:10]}")
    names = ["chrome", "firefox"]
    try:
        runs["safari"] = json.loads(fetch(f"{API}?product=safari&label=master&max-count=1"))[0]
        names.append("safari")
    except (OSError, IndexError, ValueError) as error:
        print(f"(no Safari run: {error})", file=sys.stderr)
    data = {name: results(runs[name]) for name in names}
    print("Sashfold against", ", ".join(f"{name} {runs[name]['browser_version']}" for name in names), f"\nweb-platform-tests at {revision[:10]}"
          + (f"; Safari's run is of {runs['safari']['revision']}" if "safari" in runs and not revision.startswith(runs["safari"]["revision"]) else ""))

    summary, report = [], {"revision": revision, "versions": {name: runs[name]["browser_version"] for name in names}}

    # The reference tests: a page passes or not.
    under = tuple(line.decode().strip() + "/" for line in lines("directories.txt"))
    ours = {line.decode().strip() for line in lines("passing.txt")}
    status = collections.defaultdict(dict)
    for name in names:
        for path, result in data[name].items():
            path = path.lstrip("/")
            if path.startswith(under) and result["c"][1] == 0 and result["s"] != "O":
                status[path][name] = result["s"] == "P"
    pictures = {path: got for path, got in status.items() if "chrome" in got and "firefox" in got}
    total, passed = collections.Counter(), collections.Counter()
    for path, got in pictures.items():
        for area in ("", area_of(path)):
            total[area] += 1
            passed[area, "sashfold"] += path in ours
            for name in names:
                total[area, name] += name in got
                passed[area, name] += got.get(name, False)
    summary.append(("Reference tests (pictures)", total, passed, "tests"))

    # The scripted tests: every assertion of a page counts.
    chosen = [line.decode().strip() for line in lines("harness-directories.txt")]
    under, single = tuple(path + "/" for path in chosen), set(chosen)
    counted = collections.defaultdict(lambda: collections.defaultdict(lambda: [0, 0]))
    copies = 0
    for name in names:
        for path, result in data[name].items():
            path = path.lstrip("/").split("?")[0]
            if result["c"][1] == 0 or not (path.startswith(under) or path in single):
                continue
            if WORKER_COPY.search(path):
                copies += name == "chrome"
                continue
            counted[path][name][0] += result["c"][0]
            counted[path][name][1] += result["c"][1]
    # The accessibility API tests (core-aam's aamtests) have a baseline of
    # their own, written by tools/wpt-aam.sh.
    scripted = harness_lines() + (lines("aam-passing.txt") if (LISTS / "aam-passing.txt").exists() else [])
    mine = collections.Counter(line.split(b"\t")[0].decode().split("?")[0] for line in scripted)
    total, passed, nothing = collections.Counter(), collections.Counter(), []
    for path, got in counted.items():
        if "chrome" not in got or "firefox" not in got:
            continue
        size = max(got["chrome"][1], got["firefox"][1])
        for area in ("", area_of(path)):
            total[area] += size
            passed[area, "sashfold"] += min(size, mine[path])
            for name in names:
                if name in got:
                    total[area, name] += size
                    passed[area, name] += min(size, got[name][0])
        if mine[path] == 0 and got["chrome"][0]:
            nothing.append((got["chrome"][0], path))
    summary.append(("Scripted tests (assertions)", total, passed, "assertions"))

    print()
    who = ["sashfold", *names]
    # A browser is scored over the tests it has a result for.
    rate = lambda t, p, area, name: percent(p[area, name], t[area] if name == "sashfold" else t[area, name])
    table([[title, f"{t['']:,}", *(rate(t, p, "", name) for name in who)] for title, t, p, _ in summary], ["", "compared", *who])
    # The areas furthest behind in either suite are listed in both, so that
    # an area's pictures are never shown without its scripted tests.
    listed = set()
    for _, t, p, _ in summary:
        behind = lambda area: max(p[area, "chrome"], p[area, "firefox"]) - p[area, "sashfold"]
        listed.update(sorted((area for area in t if isinstance(area, str) and area), key=behind, reverse=True)[:areas])
    for title, t, p, unit in summary:
        report[unit] = {name: {"passed": p["", name], "of": t[""] if name == "sashfold" else t["", name]} for name in who}
        behind = lambda area: max(p[area, "chrome"], p[area, "firefox"]) - p[area, "sashfold"]
        known = [area for area in t if isinstance(area, str) and area]
        print(f"\n{title}: the areas furthest behind the better of Chrome and Firefox in either suite")
        table([[area, f"{behind(area):,}", *(rate(t, p, area, name) for name in who)] for area in sorted((a for a in known if a in listed), key=behind, reverse=True)],
              ["area", f"{unit} behind", *who])
        ahead = [area for area in known if t[area] >= 50 and p[area, "sashfold"] >= max(p[area, "chrome"], p[area, "firefox"])]
        if ahead:
            print("  level with or ahead of both:", ", ".join(sorted(ahead)))
    side_by_side(summary, who, rate)
    if leads:
        print("\nScripted files where Sashfold passes nothing")
        table([[path, f"{count:,}"] for count, path in sorted(nothing, reverse=True)[:leads]], ["file", "chrome passes"])
        print(f"  {len(nothing):,} such files, {sum(count for count, _ in nothing):,} assertions")
    print(f"\n({copies:,} worker copies of scripted tests are left out: Sashfold's runner does not run them.)")
    return report


PROGRAMS = {
    "integer loop": "var s=0;for(var i=0;i<30000000;i++){s=(s+i*7)|0}",
    "floating point": "var x=0;for(var i=1;i<10000000;i++){x+=Math.sqrt(i)/i}",
    "calls": "function f(n){return n<2?n:f(n-1)+f(n-2)}f(30)",
    "objects": "var o;for(var i=0;i<3000000;i++){o={a:i,b:i+1,c:o&&o.a};o.a+=o.b}",
    "arrays": "var a=[];for(var i=0;i<1000000;i++)a.push(i^5);a.map(function(v){return v*2}).filter(function(v){return v%3==0}).reduce(function(p,q){return p+q},0);a.sort(function(p,q){return p-q})",
    "strings": "var s='';for(var i=0;i<400000;i++){s+=String.fromCharCode(65+i%26)}var n=0;for(var i=0;i<s.length;i++)n+=s.charCodeAt(i);s.split('A').join('b')",
    "maps": "var m=new Map();for(var i=0;i<500000;i++)m.set('k'+i,i);var t=0;for(var [k,v] of m)t+=v",
    "regular expressions": "var t='the quick brown fox 12345 jumps '.repeat(20000),n=0;t.replace(/(\\w+)\\s(\\d+)/g,function(){n++;return ''})",
}


def speed():
    # The engine alone, without a page around it: a page rendered headless is
    # on a clock of its own, which stands still while a script runs.
    engine = ROOT / os.environ.get("SASHFOLD_BUILD", "build-gcc") / "js_probe"
    node = shutil.which("node")
    if not engine.exists() or not node:
        print("\n(--speed needs js_probe in the build, and Node)", file=sys.stderr)
        return None

    def best(command):
        times = []
        for _ in range(3):
            began = time.monotonic()
            if subprocess.run(command, capture_output=True, timeout=120).returncode != 0:
                return None
            times.append((time.monotonic() - began) * 1000)
        return min(times)

    with tempfile.TemporaryDirectory() as folder:
        def timed(source):
            script = Path(folder) / "program.js"
            # In a function, as a page's code is.
            script.write_text("(function(){" + source + "})();\n")
            return best([str(engine), "--file", str(script), "--no-stress"]), best([node, str(script)])

        empty = timed("")
        ours, theirs = {}, {}
        for name, source in PROGRAMS.items():
            took = timed(source)
            if None not in took and None not in empty:
                ours[name], theirs[name] = (max(0.5, one - start) for one, start in zip(took, empty))
    both = [name for name in PROGRAMS if ours.get(name) and theirs.get(name)]
    if not both:
        print("\n(--speed: the programs would not run)", file=sys.stderr)
        return None
    print("\nJavaScript, milliseconds (small programs, not a browsing benchmark)")
    table([[name, f"{ours[name]:.1f}", f"{theirs[name]:.1f}", f"{ours[name] / theirs[name]:.1f}x"] for name in both], ["program", "sashfold", "node (V8)", "slower by"])
    mean = 1.0
    for name in both:
        mean *= (ours[name] / theirs[name]) ** (1 / len(both))
    print(f"  geometric mean: {mean:.1f}x")
    return {"sashfold": ours, "node": theirs, "mean": mean}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--areas", type=int, default=12, help="how many of the areas furthest behind to take from each suite")
    parser.add_argument("--leads", type=int, default=15, help="how many files that pass nothing to list (0: none)")
    parser.add_argument("--speed", action="store_true", help="time the JavaScript engine against Node's too")
    parser.add_argument("--json", type=Path, help="write the totals here as well")
    asked = parser.parse_args()
    report = compare(asked.areas, asked.leads)
    if asked.speed:
        report["speed"] = speed()
    if asked.json:
        asked.json.write_text(json.dumps(report, indent=1) + "\n")


main()
