#!/bin/bash
# An aarch64 build on an x86-64 machine, no root needed: an Alpine arm64
# sysroot (podman for the base, then the compiler's packages unpacked into
# it), clang + lld to cross-build, qemu-aarch64 to run. Static binaries.
#   tools/cross/a64-setup.sh            # makes build-a64-sysroot/ and build-a64/
#   cmake --build build-a64 --target wasm_spec
#   qemu-aarch64 build-a64/tests/wasm_spec wasm-testsuite tests/wasm-spec/files.txt tests/wasm-spec/passing.txt
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
sysroot="$root/build-a64-sysroot"
for tool in podman clang++ ld.lld qemu-aarch64 python3; do
    command -v "$tool" >/dev/null || { echo "a64-setup: $tool is needed" >&2; exit 1; }
done
if [ ! -d "$sysroot/usr/include/c++" ]; then
    mkdir -p "$sysroot"
    podman pull -q --arch arm64 docker.io/library/alpine:3.24 >/dev/null
    id=$(podman create --arch arm64 docker.io/library/alpine:3.24 /bin/true)
    podman export "$id" | tar -x -C "$sysroot"
    podman rm -f "$id" >/dev/null
    (cd "$sysroot" && mkdir -p .pkgs && cd .pkgs && python3 -I "$root/tools/cross/alpine-sysroot.py" "$sysroot" g++ musl-dev linux-headers libstdc++-dev)
fi
cmake -S "$root" -B "$root/build-a64" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE="$root/tools/cross/aarch64-musl.cmake"
