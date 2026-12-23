#!/usr/bin/env python3
"""Reads pytest's JUnit report of an accessibility API run and compares it
with the baseline: one line per passing test, "<file>\\t<test name>", the
file relative to the checkout (core-aam/aamtests/role/button.py).

    score.py <report.xml> <checkout> <baseline> [--update] [--only <text>]

Prints the total, every REGRESSION (in the baseline, not passing now) and the
new passes; with --update (a whole run only) writes the baseline. Exits 1
when anything regressed."""
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path


def main():
    args = sys.argv[1:]
    update = "--update" in args
    only = args[args.index("--only") + 1] if "--only" in args else None
    report, checkout, baseline = (Path(a) for a in args[:3])
    checkout = checkout.resolve()

    passing, total, skipped = set(), 0, 0
    for case in ET.parse(report).getroot().iter("testcase"):
        if case.find("skipped") is not None:
            skipped += 1
            continue
        # classname is the file's module path from the root directory pytest
        # was given ("aamtests.role.button"); file is not always written.
        parts = case.get("classname", "").split(".")
        name = case.get("name", "")
        manual = re.fullmatch(r"test_step\[(.+?)\|(.*)\]", name) if parts[-1] == "atta_manual" else None
        if manual:
            # A manual test's step: "<file>|<step title>".
            path, name = manual.group(1), manual.group(2)
        else:
            path = "core-aam/" + "/".join(parts) + ".py"
        total += 1
        if case.find("failure") is None and case.find("error") is None:
            passing.add(f"{path}\t{name}")

    known = set()
    if baseline.exists():
        known = {line for line in baseline.read_text(encoding="utf-8").splitlines() if line.strip() and not line.startswith("#")}
    if only:
        known = {line for line in known if only in line}
    regressions = sorted(known - passing)
    new = sorted(passing - known)

    print(f"wpt accessibility API: {len(passing)} / {total} tests passing ({skipped} not for this platform)")
    for line in regressions:
        print("REGRESSION", line.replace("\t", " "))
    for line in new:
        print("NEW", line.replace("\t", " "))
    if update:
        if only:
            sys.exit("--update needs the whole run, not --only")
        if regressions:
            sys.exit(f"REFUSED: --update would drop {len(regressions)} passing test(s)")
        baseline.write_text("# The accessibility API tests that pass, one per line: <file>\\t<test>.\n"
                            "# Written by tools/wpt-aam.sh --update.\n"
                            + "".join(line + "\n" for line in sorted(passing)), encoding="utf-8")
        print(f"blessed {len(passing)} passing tests into {baseline}")
    elif new:
        print(f"RATCHET: {len(new)} new pass(es) - bless them with --update")
    sys.exit(1 if regressions else 0)


if __name__ == "__main__":
    main()
