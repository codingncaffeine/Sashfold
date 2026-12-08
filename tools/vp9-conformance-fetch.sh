#!/usr/bin/env bash
# Fetches the WebM project's VP9 test vectors that tests/vp9_conformance
# decodes (the list is tests/vp9-conformance/streams.txt), each with its
# .md5 file of the frames it shows, from the project's public test-data
# bucket into vp9-conformance/, one file at a time.
#   tools/vp9-conformance-fetch.sh [repo root]
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
out="$root/vp9-conformance"
list="$root/tests/vp9-conformance/streams.txt"
base="https://storage.googleapis.com/downloads.webmproject.org/test_data/libvpx"
command -v curl >/dev/null || { echo "curl is needed" >&2; exit 2; }
mkdir -p "$out"
grep -v '^\s*#' "$list" | awk 'NF { print $1 }' | while read -r name; do
    for file in "$name" "$name.md5"; do
        [ -s "$out/$file" ] && continue
        curl -sfL --retry 3 -o "$out/$file.part" "$base/$file" && mv "$out/$file.part" "$out/$file" \
            || { echo "could not fetch $file" >&2; rm -f "$out/$file.part"; }
    done
done
echo "fetched into $out"
