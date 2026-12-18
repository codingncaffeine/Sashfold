#!/bin/bash
# Holds two builds of the painter to the same bytes: renders a set of pages
# with each binary's --render and compares the PNG files.
#
#   tools/paint-compare.sh <first sashfold> <second sashfold> <work folder> [<wpt checkout>]
#
# The pages are every .html under tests/ and, when a WPT checkout is given,
# about 130 of its CSS reference-test pages taken evenly from the folders
# that paint the most kinds of thing. Nothing opens a window: every run has a
# mode flag and a profile of its own under the work folder. Exit 0 when every
# pair is identical; the pages that differ are listed otherwise.
set -u
if [ $# -lt 3 ]; then
  echo "usage: $0 <first sashfold> <second sashfold> <work folder> [<wpt checkout>]" >&2
  exit 2
fi
FIRST=$(realpath "$1"); SECOND=$(realpath "$2"); WORK=$3; WPT=${4:-}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
JOBS=${JOBS:-6}
mkdir -p "$WORK/first" "$WORK/second" "$WORK/profile-first" "$WORK/profile-second"
WORK=$(realpath "$WORK")
unset DISPLAY WAYLAND_DISPLAY
export DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent PULSE_SERVER=unix:/nonexistent PIPEWIRE_REMOTE=/nonexistent

LIST="$WORK/pages.txt"
find "$ROOT/tests" -name '*.html' | sort > "$LIST"
if [ -n "$WPT" ]; then
  for folder in css-backgrounds css-transforms css-masking filter-effects compositing css-text-decor css-images css-ui \
      css-overflow css-writing-modes css-multicol css-color css-break; do
    find "$WPT/css/$folder" -maxdepth 2 \( -name '*.html' -o -name '*.xht' \) ! -name '*-ref*' ! -path '*/support/*' \
        ! -path '*/reference/*' | sort | awk 'NR % 40 == 7' | head -10
  done >> "$LIST"
fi

render_one() {
  page=$1
  name=$(echo "$page" | md5sum | cut -c1-12)
  for which in first second; do
    if [ $which = first ]; then binary=$FIRST; else binary=$SECOND; fi
    timeout 120 "$binary" --render "$page" -o "$WORK/$which/$name.png" --width 1000 --max-height 6000 \
        --profile "$WORK/profile-$which" > "$WORK/$which/$name.log" 2>&1
  done
  if [ ! -s "$WORK/first/$name.png" ] || [ ! -s "$WORK/second/$name.png" ]; then
    echo "MISSING $page"
  elif cmp -s "$WORK/first/$name.png" "$WORK/second/$name.png"; then
    echo "same $page"
  else
    echo "DIFFERENT $page ($name)"
  fi
}
export -f render_one
export FIRST SECOND WORK

xargs -a "$LIST" -d '\n' -P "$JOBS" -I{} bash -c 'render_one "$1"' _ {} > "$WORK/result.txt"
same=$(grep -c '^same' "$WORK/result.txt")
different=$(grep -c '^DIFFERENT' "$WORK/result.txt")
missing=$(grep -c '^MISSING' "$WORK/result.txt")
grep -v '^same' "$WORK/result.txt"
echo "$(wc -l < "$LIST") pages: $same identical, $different different, $missing not rendered by both"
[ "$different" -eq 0 ] && [ "$missing" -eq 0 ]
