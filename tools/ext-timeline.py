#!/usr/bin/env python3
"""Reads what SASHFOLD_EXT_TIMELINE wrote (src/core/Timeline.h) and says what went wrong in it.

  tools/ext-timeline.py <timeline>...            what went wrong, ranked by how many of the files show it
  tools/ext-timeline.py --around <text> <timeline> [lines]   the lines around the first one with the text

A file is one run. In a list of several, each is called by the name of its folder.
"""
import collections, os, re, sys

LINE = re.compile(r"^\[(\d+\.\d+)\] (.*?) \| (.*)$")
SLOW_MS = 1000


def plain(text):
    """The text without what differs from run to run: ids, numbers, addresses."""
    text = re.sub(r"(chrome|moz)-extension://[^/\s\"]+", r"\1-extension://ID", text)
    text = re.sub(r"\b[a-p]{32}\b|\{[0-9a-f-]{36}\}|\b[0-9a-f]{8}-[0-9a-f-]{27}\b", "ID", text)
    text = re.sub(r"127\.0\.0\.1:\d+", "HOST", text)
    return re.sub(r"\d{2,}", "N", text)[:170]


def read(path):
    found = collections.defaultdict(set)
    asked = {}  # the number of an answer to come: who asked, when, for what
    last = 0.0
    with open(path, errors="replace") as lines:
        for line in lines:
            m = LINE.match(line.rstrip("\n"))
            if not m:
                continue
            at, who, what = float(m[1]), m[2], m[3]
            last = at
            part = who.split()[2] if who.startswith("#") and len(who.split()) > 2 else who.split()[0]
            if what.startswith("call "):
                method = what.split(" ", 2)[1]
                if m := re.search(r" -> answered later, as (\d+)$", what):
                    asked[int(m[1])] = (who, at, method)
                elif m := re.search(r" -> ERROR (.*)$", what):
                    found["calls that failed"].add(f"{method}: {plain(m[1])} ({part})")
            elif what.startswith("hears "):
                if m := re.match(r'hears \{"type":"reply","id":(\d+)(.*) after (\d+) ms$', what):
                    whose = asked.pop(int(m[1]), None)
                    if whose:
                        if m2 := re.match(r',"error":"((?:[^"\\]|\\.)*)', m[2]):
                            found["calls that failed"].add(f"{whose[2]}: {plain(m2[1])} ({part})")
                        if (at - whose[1]) * 1000 > SLOW_MS:
                            found[f"answers that took more than {SLOW_MS} ms"].add(f"{whose[2]} ({part})")
                    if int(m[3]) > SLOW_MS:
                        found[f"events heard more than {SLOW_MS} ms after they were sent"].add(f"reply ({part})")
                elif m := re.search(r'"(?:type":"(?!event)|name":")([\w.]+)".* after (\d+) ms$', what):
                    if int(m[2]) > SLOW_MS:
                        found[f"events heard more than {SLOW_MS} ms after they were sent"].add(f"{m[1]} ({part})")
            elif what.startswith("missing "):
                found["names that are not there"].add(what.split()[1])
            elif what.startswith("has no listener for "):
                found["events nobody listened for"].add(f"{what[20:]} ({who.split()[-1]})")
            elif what.startswith("never heard ") or "never hears" in what:
                m = re.search(r'"name":"([\w.]+)"|"type":"([\w.]+)"', what)
                found["events that were never heard"].add((m[1] or m[2]) if m else plain(what))
            elif what.startswith(("console error", "console warn")):
                found["errors and warnings"].add(plain(what[8:]))
            elif what.startswith("request refused"):
                found["requests refused"].add(plain(re.sub(r"request refused by .*?: ", "", what)))
    for who, at, method in asked.values():
        if last - at > 1:  # (what was asked as the run ended had no time for one)
            found["calls that were never answered"].add(f"{method} ({who.split()[2] if len(who.split()) > 2 else who})")
    return found


def main(arguments):
    if arguments[:1] == ["--around"] and len(arguments) >= 3:
        lines = open(arguments[2], errors="replace").read().split("\n")
        room = int(arguments[3]) if len(arguments) > 3 else 15
        for i, line in enumerate(lines):
            if arguments[1] in line:
                print("\n".join(lines[max(0, i - room):i + room + 1]))
                return 0
        print("no line has that text")
        return 1
    if not arguments or arguments[0].startswith("-"):
        print(__doc__)
        return 2
    table = collections.defaultdict(lambda: collections.defaultdict(set))
    for path in arguments:
        name = os.path.basename(os.path.dirname(os.path.abspath(path)))[:3] if len(arguments) > 1 else "here"
        for title, items in read(path).items():
            for item in items:
                table[title][item].add(name)
    order = ["calls that were never answered", "calls that failed", "names that are not there", "errors and warnings",
             f"answers that took more than {SLOW_MS} ms", f"events heard more than {SLOW_MS} ms after they were sent",
             "events that were never heard", "events nobody listened for", "requests refused"]
    for title in order:
        if title not in table:
            continue
        print(f"\n== {title}")
        for item, names in sorted(table[title].items(), key=lambda kv: (-len(kv[1]), kv[0])):
            print(f"{len(names):3d}  {item}" + (f"   [{' '.join(sorted(names))}]" if len(arguments) > 1 else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
