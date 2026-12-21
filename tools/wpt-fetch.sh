#!/usr/bin/env bash
# Fetches the web-platform-tests checkout the CSS reference-test runner
# scores against: a shallow, blob-less clone of github.com/web-platform-tests/wpt
# holding only the directories in tests/wpt/directories.txt and
# tests/wpt/harness-directories.txt plus the
# suite's shared fonts, images, common, resources, css/support and css/reference trees
# and the pages the embedded-content tests load
# (html/semantics/embedded-content/resources), at the revision pinned in tests/wpt/REVISION. About 30k files; nothing of it is
# committed here (wpt/ is ignored).
#
#   tools/wpt-fetch.sh [checkout-dir]      (default: wpt/ at the repo root)
#
# Run it again after moving REVISION: it fetches the new commit into the
# same checkout. Then: build/wpt_reftest wpt tests/wpt/directories.txt
# tests/wpt/passing.txt [--update].
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
dest="${1:-$root/wpt}"
remote="https://github.com/web-platform-tests/wpt.git"

revision="$(grep -v '^#' "$root/tests/wpt/REVISION" | grep -v '^[[:space:]]*$' | head -1)"
if [ -z "$revision" ]; then
  echo "tests/wpt/REVISION names no revision" >&2
  exit 1
fi
mapfile -t dirs < <(cat "$root/tests/wpt/directories.txt" "$root/tests/wpt/harness-directories.txt" | grep -v '^#' | grep -v '^[[:space:]]*$')
# interfaces/ is the Web IDL of every specification, which the suite's own
# idlharness tests read to check that an engine exposes each interface, its
# attributes and its methods with the shape the spec gives them: the
# cheapest census there is of what an engine has not got.
# service-workers/service-worker/resources holds with_iframe(), which tests
# outside service workers (BroadcastChannel's among them) borrow.
dirs+=(css/support css/reference fonts images common resources interfaces html/semantics/embedded-content/resources html/canvas/resources
  service-workers/service-worker/resources)
# The helper files tests load from outside their own directories.
mapfile -t helpers < <(grep -v '^#' "$root/tests/wpt/helper-directories.txt" | grep -v '^[[:space:]]*$')
dirs+=("${helpers[@]}")

if [ ! -d "$dest/.git" ]; then
  git clone --no-checkout --depth 1 --filter=blob:none "$remote" "$dest"
  # Some test paths run past Windows' default path limit.
  git -C "$dest" config core.longpaths true
fi
git -C "$dest" sparse-checkout set "${dirs[@]}"
if ! git -C "$dest" cat-file -e "$revision^{commit}" 2>/dev/null; then
  git -C "$dest" fetch --depth 1 origin "$revision"
fi
git -C "$dest" checkout --quiet --detach "$revision"
echo "wpt at $(git -C "$dest" rev-parse HEAD) in $dest"
