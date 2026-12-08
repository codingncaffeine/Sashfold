#!/usr/bin/env bash
# Fetches the WebAssembly specification's test suite (github.com/WebAssembly/testsuite,
# the .wast scripts the reference interpreter runs) at the revision pinned in
# tests/wasm-spec/REVISION into wasm-testsuite/ (ignored, never committed).
#   tools/wasm-testsuite-fetch.sh [checkout-dir]
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
dest="${1:-$root/wasm-testsuite}"
revision="$(grep -v '^#' "$root/tests/wasm-spec/REVISION" | grep -v '^[[:space:]]*$' | head -1)"
if [ ! -d "$dest/.git" ]; then
  git clone --no-checkout --filter=blob:none https://github.com/WebAssembly/testsuite.git "$dest"
fi
git -C "$dest" fetch --depth 1 origin "$revision"
git -C "$dest" checkout --quiet --detach "$revision"
echo "wasm-testsuite at $(git -C "$dest" rev-parse --short HEAD)"
