#!/usr/bin/env bash
# The web-platform-tests that read the browser through the platform's
# accessibility API (core-aam/aamtests: roles, states and attributes over
# AT-SPI2), run as the suite wrote them, under pytest, against one Sashfold
# that serves its tree on an accessibility bus of its own; and the ATK steps
# of the suites' manual accessibility tests, checked by atta_manual.py.
#
#   tools/wpt-aam.sh [--update] [--only <text>] [pytest options...]
#
# SASHFOLD_BUILD names the build (build-gcc). The baseline is
# tests/wpt/aam-passing.txt; a test in it that fails is a REGRESSION and the
# script exits 1; --update (a whole run) blesses the new passes.
#
# Nothing is seen or heard and the desktop's buses are never used: the script
# runs itself again under a session bus of its own, starts an accessibility
# bus and the registry on it, and the browser with no window. Every process
# it starts is stopped by its own PID. pytest is the system's, or else comes
# from a virtual environment in the cache folder, made on the first run;
# Atspi is the system's (at-spi2-core and Python's gi).
set -u
here=$(cd "$(dirname "$0")/.." && pwd)
if [ -z "${SASHFOLD_AAM_INNER:-}" ]; then
    unset DISPLAY WAYLAND_DISPLAY
    export PULSE_SERVER=unix:/nonexistent PIPEWIRE_REMOTE=/nonexistent
    runtime=$(mktemp -d "${TMPDIR:-/tmp}/sashfold-aam-XXXXXX") || exit 2
    chmod 700 "$runtime"
    SASHFOLD_AAM_INNER=1 XDG_RUNTIME_DIR=$runtime DBUS_SESSION_BUS_ADDRESS= dbus-run-session -- "$0" "$@"
    status=$?
    rm -rf "$runtime"
    exit $status
fi
case "${DBUS_SESSION_BUS_ADDRESS:-}" in
    "" | */run/user/*) echo "wpt-aam: not on a bus of its own" >&2; exit 99 ;;
esac

update=() only=() rest=()
while [ $# -gt 0 ]; do
    case "$1" in
        --update) update=(--update) ;;
        --only) only=(--only "$2"); shift ;;
        *) rest+=("$1") ;;
    esac
    shift
done

build=${SASHFOLD_BUILD:-build-gcc}
case "$build" in /*) browser="$build/sashfold" ;; *) browser="$here/$build/sashfold" ;; esac
checkout="$here/wpt"
baseline="$here/tests/wpt/aam-passing.txt"
[ -x "$browser" ] || { echo "wpt-aam: no browser at $browser" >&2; exit 2; }
[ -d "$checkout/core-aam/aamtests" ] || { echo "wpt-aam: no core-aam in $checkout (tools/wpt-fetch.sh)" >&2; exit 2; }

# The system's Python when it has pytest; else one in the cache folder that
# shares the system's packages (for Atspi) and has pytest of its own.
python=python3
if ! python3 -c 'import pytest' 2>/dev/null; then
    venv="${XDG_CACHE_HOME:-$HOME/.cache}/sashfold-aam/venv"
    if ! "$venv/bin/python" -c 'import pytest' 2>/dev/null; then
        python3 -m venv --system-site-packages "$venv" && "$venv/bin/python" -m pip install --quiet "pytest==8.3.5" \
            || { echo "wpt-aam: could not make the virtual environment at $venv" >&2; exit 2; }
    fi
    python="$venv/bin/python"
fi
"$python" -c 'import gi; gi.require_version("Atspi", "2.0")' 2>/dev/null \
    || { echo "wpt-aam: the system's Atspi typelib is missing (at-spi2-core and Python's gi)" >&2; exit 2; }
# The registry, where the distribution keeps it.
registryd=""
for candidate in /usr/libexec/at-spi2-registryd /usr/lib/at-spi2-registryd /usr/lib/at-spi2-core/at-spi2-registryd; do
    [ -x "$candidate" ] && { registryd=$candidate; break; }
done
[ -n "$registryd" ] || { echo "wpt-aam: no at-spi2-registryd (at-spi2-core)" >&2; exit 2; }

work="$XDG_RUNTIME_DIR/work"
mkdir -p "$work/pages" "$work/profile"
: > "$work/commands"

exec 7> "$work/a11y-address"
dbus-daemon --config-file=/usr/share/defaults/at-spi2/accessibility.conf --address="unix:abstract=sashfold-aam-$$-$RANDOM" \
    --nofork --print-address=7 > "$work/a11y-bus.log" 2>&1 &
bus=$!
address=""
for _ in $(seq 1 50); do
    address=$(head -1 "$work/a11y-address" 2>/dev/null)
    [ -n "$address" ] && break
    sleep 0.1
done
[ -n "$address" ] || { kill $bus; wait $bus; echo "wpt-aam: the accessibility bus did not start" >&2; exit 2; }
export AT_SPI_BUS_ADDRESS=$address
"$registryd" > "$work/registry.log" 2>&1 &
registry=$!
for _ in $(seq 1 50); do
    busctl --address="$address" status org.a11y.atspi.Registry > /dev/null 2>&1 && break
    sleep 0.1
done

printf 'accessibility-serve 3600000 %s %s\n' "$work/stop" "$work/commands" > "$work/serve.txt"
# A runaway page stops at 8 GB of data, alone; a sanitizer build is left
# unlimited, since its shadow memory is reserved past any data limit.
limit=8000000
grep -aq __asan_init "$browser" && limit=unlimited
(ulimit -d $limit; exec timeout 3600 "$browser" --script "$work/serve.txt" --profile "$work/profile") > "$work/browser.log" 2>&1 &
browser_pid=$!

keep=""
[ -n "${SASHFOLD_AAM_KEEP:-}" ] && keep=$(realpath -m "$SASHFOLD_AAM_KEEP")
cd "$checkout/core-aam"
# The test files, named one by one as the suite's own runner names them
# (their names are not pytest's test_*.py).
mapfile -t files < <(find aamtests -name '*.py' -not -path 'aamtests/support/*' -not -name '__init__.py' -not -name 'conftest.py' | sort)
# And the manual tests' ATK steps, checked as an ATTA would (atta_manual.py).
files+=("$here/tools/wpt-aam/atta_manual.py")
report="$work/report.xml"
selection=()
[ ${#only[@]} -gt 0 ] && selection=(-k "${only[1]}")
SASHFOLD_AAM_COMMANDS="$work/commands" SASHFOLD_AAM_PAGES="$work/pages" SASHFOLD_AAM_CHECKOUT="$checkout" PYTHONPATH="$here/tools/wpt-aam:$checkout/core-aam" \
    PYTHONDONTWRITEBYTECODE=1 "$python" -m pytest --noconftest -p sashfold_aam -p aamtests.support.fixtures_a11y_api \
    -p no:cacheprovider -W ignore::DeprecationWarning --rootdir "$checkout/core-aam" -q -rN --junitxml "$report" "${selection[@]}" "${rest[@]}" "${files[@]}" > "$work/pytest.log" 2>&1
tail -3 "$work/pytest.log"

touch "$work/stop"
wait $browser_pid
kill $registry 2>/dev/null; wait $registry 2>/dev/null
kill $bus 2>/dev/null; wait $bus 2>/dev/null

status=2
[ -f "$report" ] && { "$python" "$here/tools/wpt-aam/score.py" "$report" "$checkout" "$baseline" "${update[@]}" "${only[@]}"; status=$?; }
if [ -n "$keep" ]; then
    mkdir -p "$keep" && cp "$work/pytest.log" "$work/browser.log" "$report" "$keep/" 2>/dev/null
fi
exit $status
