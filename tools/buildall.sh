#!/usr/bin/env bash
# Build and test every compiler lane available on this machine, then run
# pledge-check on the produced binary. A lane whose compiler is absent is
# SKIPped loudly (CI still covers it); a lane that fails fails the script.
#
# The suites that test the engine rather than the compiler — the WPT
# runners, test262 and the codec conformance runs, most of the time — run
# in the gcc lane alone (the build that ships); the other lanes build
# everything and run the rest, which is where a compiler's own difference
# shows. BUILDALL_FULL=1 runs every suite in every lane. Tests run four at
# a time (BUILDALL_JOBS), the builds at the machine's quarter.
#
# Windows: run from a shell with MSYS2 mingw64 on PATH (g++, cmake, ninja).
set -uo pipefail
# Nothing here is seen or heard: no display, no session bus, no sound server.
unset DISPLAY WAYLAND_DISPLAY
export DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent PULSE_SERVER=unix:/nonexistent PIPEWIRE_REMOTE=/nonexistent
cd "$(dirname "$0")/.." || exit 1

overall=0

run_lane() {
    local lane="$1" cxx="$2" stdlib="${3:-}"
    if ! command -v "$cxx" > /dev/null 2>&1; then
        echo "[$lane] SKIP — $cxx not on PATH (CI covers this lane)"
        return 0
    fi
    local -a flags=()
    if [ -n "$stdlib" ]; then
        # A standard library this machine has not got is not a failure: the
        # lane that needs it still runs in CI.
        if ! echo 'int main() { return 0; }' \
            | "$cxx" -x c++ -std=c++23 "-stdlib=$stdlib" -fsyntax-only - > /dev/null 2>&1; then
            echo "[$lane] SKIP — $cxx has no $stdlib here (CI covers this lane)"
            return 0
        fi
        flags=(-DCMAKE_CXX_FLAGS="-stdlib=$stdlib" -DCMAKE_EXE_LINKER_FLAGS="-stdlib=$stdlib")
    fi
    local heavy=""
    if [ "$lane" != gcc ] && [ "${BUILDALL_FULL:-0}" != 1 ]; then
        heavy='^(wpt_testharness|wpt_reftest|wpt_url|test262|sbr_conformance|h264_conformance|h264_conformance_playback|vp9_conformance)$'
    fi
    echo "[$lane] configure + build + test ($cxx${stdlib:+, $stdlib}${heavy:+, conformance suites left to the gcc lane})"
    if cmake -S . -B "build-$lane" -G Ninja -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_CXX_COMPILER="$cxx" "${flags[@]}" > "build-$lane.configure.log" 2>&1 \
        && cmake --build "build-$lane" > "build-$lane.build.log" 2>&1 \
        && ctest --test-dir "build-$lane" -j "${BUILDALL_JOBS:-4}" --output-on-failure ${heavy:+-E "$heavy"} > "build-$lane.test.log" 2>&1; then
        mv -f "build-$lane".*.log "build-$lane/" 2> /dev/null
        echo "[$lane] PASS"
    else
        echo "[$lane] FAIL — logs:"
        tail -n 25 "build-$lane.build.log" 2> /dev/null || tail -n 25 "build-$lane.configure.log"
        overall=1
    fi
}

run_lane gcc g++
run_lane clang clang++
# macOS builds against libc++, and the two standard libraries do not declare
# the same names in the same headers: a name one of them pulls in changes
# which overload a call finds, and a type one of them spells differently
# changes what an arithmetic expression means. Both have broken the macOS
# lane from code that built and passed here, so libc++ is a lane of its own.
run_lane libcxx clang++ libc++

binary="build-gcc/sashfold"
[ -f "$binary.exe" ] && binary="$binary.exe"
if [ -f "$binary" ]; then
    bash tools/pledge-check.sh "$binary" || overall=1
else
    echo "pledge-check: no gcc-lane binary to inspect"
fi
bash tools/egress-check.sh || overall=1

if [ "$overall" -eq 0 ]; then
    echo "buildall: all lanes green"
else
    echo "buildall: FAILURES above"
fi
exit "$overall"
