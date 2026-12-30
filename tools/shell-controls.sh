#!/bin/bash
# Planted-fault controls for the shell's scripts: proof that a script's
# assertions can see the faults they were written against.
#
# A test that passes says the code is right only if it would have failed
# were the code wrong. A .controls file beside a script (tests/shell/
# <name>.controls) lists faults to plant in the source, one at a time, and
# for each the script lines that must then fail — those and no others:
#
#   script tests/shell/frame.script
#   args --theme tests/shell/frame-theme.json
#   binary shell_webauthn
#   env SASHFOLD_ENGINES=1 SASHFOLD_SCRIPT_THREADS=1
#
#   control ring
#   file src/core/Bitmap.cpp
#   fails 68 69 111
#   plant s~the text as it stands~the text with the fault~
#
# In `args`, a path under tests/ is taken from the source tree, and {build}
# is the build folder (a file the build writes, like the test font), {root}
# the source tree's root (a file outside tests/, like a theme in themes/).
# `binary` (optional) names the build target that runs the script instead of
# the browser: a test program of the tests' own that drives the same --script
# runner with commands of its own (shell_webauthn plugs software security
# keys into the window). It is built with the browser for every control.
# `env` (optional) is set in the environment of the script's run: a fault in
# what only a page on a thread of its own goes through is seen only by a run
# that gives pages their own threads, which the two variables above do.
# `plant` is a perl substitution over the whole file (\n between lines), its
# delimiter never inside its texts. Its text must be found exactly once.
# A control MATCHES when the planted tree builds,
# the script fails, and the lines that failed are exactly `fails`. Anything
# else — the plant landing nowhere or twice, the build breaking, the script
# passing or never ending, other lines failing — is reported as what it is, and the run
# fails. The source is put back from a copy after every control, on any
# exit, and at the start of a run that finds a copy left by one that was
# killed; at the end it is compared byte for byte and the tree rebuilt.
#
#   tools/shell-controls.sh [--build-dir build-controls] [--self-test] [file.controls ...]
#
# The planted trees are built in a folder of their own (build-controls,
# configured here the first time): a binary with a fault planted in it is not
# one anybody should find where they keep the build they run.
#
# With no files, every tests/shell/*.controls. --self-test proves the runner
# itself on the first control it is given: it must MATCH with its own
# prediction, MISMATCH with a wrong one, and say so when a plant lands nowhere.
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
# A planted tree is a whole build beside whatever else the machine is doing:
# a quarter of the processors, fewer when half the free memory would not
# hold that many compilers, at a low priority; and should memory run out all
# the same, what this script started goes first.
jobs=$(( $( (nproc --all || sysctl -n hw.ncpu || echo 8) 2>/dev/null | head -1) / 4 ))
free_mb=$(awk '/^MemAvailable:/ { print int($2 / 1024) }' /proc/meminfo 2>/dev/null)
if [ -n "${free_mb:-}" ] && [ "$jobs" -gt $((free_mb / 2 / 1000)) ]; then jobs=$((free_mb / 2 / 1000)); fi
[ "$jobs" -ge 1 ] || jobs=1
{ echo 1000 > /proc/self/oom_score_adj; } 2>/dev/null
renice -n 10 -p $$ > /dev/null 2>&1
build="build-controls"
self_test=0
files=()
while [ $# -gt 0 ]; do
    case "$1" in
    --build-dir) build=$2; shift 2 ;;
    --self-test) self_test=1; shift ;;
    *) files+=("$1"); shift ;;
    esac
done
[ ${#files[@]} -eq 0 ] && files=("$root"/tests/shell/*.controls)
if [ ! -f "$root/$build/CMakeCache.txt" ]; then
    cmake -S "$root" -B "$root/$build" -G Ninja -DCMAKE_BUILD_TYPE=Release > /dev/null || { echo "could not configure $build"; exit 1; }
fi
binary="$root/$build/sashfold"
keep="$root/$build/controls-backup"
logs="$root/$build/controls-logs"
mkdir -p "$logs" "$root/$build/test-downloads"

# Put back whatever a copy is held of, and drop the copy.
restore() {
    [ -d "$keep" ] || return 0
    (cd "$keep" && find . -type f -print) | while read -r held; do
        cmp -s "$keep/$held" "$root/$held" || cp "$keep/$held" "$root/$held"
    done
}
forget() { [ -d "$keep" ] && find "$keep" -type f -delete && find "$keep" -depth -type d -empty -delete; return 0; }
if [ -d "$keep" ] && [ -n "$(find "$keep" -type f -print -quit)" ]; then
    echo "a copy of the source from a run that did not finish: putting it back first"
    restore
    forget
fi
trap 'restore' EXIT

hold() { # keep a copy of a source file before its first plant
    local file=$1
    [ -f "$keep/$file" ] && return 0
    mkdir -p "$keep/$(dirname "$file")" && cp "$root/$file" "$keep/$file"
}

matched=0
total=0
touched=()

# The program a control runs: the browser, or the test program `binary` names.
program_of() {
    local target=$1
    if [ -z "$target" ]; then echo "$binary"; return; fi
    if [ -x "$root/$build/tests/$target" ]; then echo "$root/$build/tests/$target"; else echo "$root/$build/$target"; fi
}

# run_control <script> <args> <name> <file> <predicted> <plant> [binary target] [environment] → prints one line, returns 0 on MATCH
run_control() {
    local script=$1 args=$2 name=$3 file=$4 predicted=$5 plant=$6 target=${7:-} environment=${8:-}
    restore
    hold "$file"
    local known=0
    for one in "${touched[@]:-}"; do [ "$one" = "$file" ] && known=1; done
    [ $known -eq 0 ] && touched+=("$file")
    local count
    # How many places the plant's text is found in, counted before anything
    # is changed: a substitution replaces the first and says 1 however many
    # there are, and a fault planted in the wrong one of two is a control
    # of something else.
    count=$(PLANT="$plant" perl -0pi -e 'our $c = 0; my $p = $ENV{PLANT}; my @part = split /\Q@{[substr($p, 1, 1)]}\E/, $p, -1; my $flags = $part[3] // ""; $flags =~ s/[^msix]//g; my $re = (length $flags ? "(?$flags)" : "") . $part[1]; $c++ while $_ =~ /$re/g; if ($c == 1) { eval "\$_ =~ $p"; die $@ if $@; } END { print STDERR $c }' "$root/$file" 2>&1 >/dev/null)
    if [ "$count" != "1" ]; then echo "CONTROL $name: the plant did not land once (its text is found $count times) in $file"; return 1; fi
    if cmp -s "$root/$file" "$keep/$file"; then echo "CONTROL $name: the source is unchanged"; return 1; fi
    # shellcheck disable=SC2086
    if ! cmake --build "$root/$build" --parallel "$jobs" --target sashfold sashfold_test_sans $target > "$logs/$name.build.log" 2>&1; then
        echo "CONTROL $name: the planted tree did not BUILD ($logs/$name.build.log)"; return 1
    fi
    # Run from the logs folder, with the script and what its arguments name
    # made absolute: a golden that fails writes the frame it got beside
    # where it runs, and that is not to be the source tree. {build} in the
    # arguments is the build folder, for a file the build writes.
    local there_args=${args//tests\//$root/tests/}
    there_args=${there_args//\{build\}/$root/$build}
    there_args=${there_args//\{root\}/$root}
    # shellcheck disable=SC2086
    local program
    program=$(program_of "$target")
    # shellcheck disable=SC2086
    (cd "$logs" && env $environment timeout "${CONTROL_TIMEOUT:-300}" "$program" --script "$root/$script" $there_args --downloads "$root/$build/test-downloads") > "$logs/$name.run.log" 2>&1
    local rc=$?
    local got
    got=$(grep -o "^FAIL line [0-9]*" "$logs/$name.run.log" | awk '{print $3}' | tr '\n' ' ' | sed 's/ $//')
    if [ $rc -eq 0 ]; then echo "CONTROL $name: the script PASSED with the fault planted"; return 1; fi
    if [ $rc -eq 124 ]; then echo "CONTROL $name: the script did not END in ${CONTROL_TIMEOUT:-300} s (failed lines so far: $got)"; return 1; fi
    if [ "$got" = "$predicted" ]; then echo "CONTROL $name: MATCH (failed lines: $got)"; return 0; fi
    echo "CONTROL $name: MISMATCH predicted [$predicted] got [$got]"
    return 1
}

# Reads a .controls file into parallel arrays.
names=(); sources=(); predictions=(); plants=(); scripts=(); arguments=(); targets=(); environments=()
read_controls() {
    local path=$1 script="" args="" target="" environment="" name="" file="" fails="" plant=""
    flush() {
        [ -z "$name" ] && return 0
        if [ -z "$script" ] || [ -z "$file" ] || [ -z "$plant" ]; then echo "$path: control $name lacks a script, a file or a plant"; exit 2; fi
        names+=("$name"); sources+=("$file"); predictions+=("$fails"); plants+=("$plant"); scripts+=("$script"); arguments+=("$args"); targets+=("$target")
        environments+=("$environment")
        name=""; file=""; fails=""; plant=""
    }
    while IFS= read -r line || [ -n "$line" ]; do
        case "$line" in
        "#"*|"") ;;
        "script "*) script=${line#script } ;;
        "args "*) args=${line#args } ;;
        "binary "*) target=${line#binary } ;;
        "env "*) environment=${line#env } ;;
        "control "*) flush; name=${line#control } ;;
        "file "*) file=${line#file } ;;
        "fails "*) fails=${line#fails } ;;
        "plant "*) plant=${line#plant } ;;
        *) echo "$path: not understood: $line"; exit 2 ;;
        esac
    done < "$path"
    flush
}
for path in "${files[@]}"; do read_controls "$path"; done
if [ ${#names[@]} -eq 0 ]; then echo "no controls to run"; exit 2; fi

if [ $self_test -eq 1 ]; then
    ok=1
    run_control "${scripts[0]}" "${arguments[0]}" "selftest-as-written" "${sources[0]}" "${predictions[0]}" "${plants[0]}" "${targets[0]}" "${environments[0]}" || ok=0
    out=$(run_control "${scripts[0]}" "${arguments[0]}" "selftest-wrong-prediction" "${sources[0]}" "999999" "${plants[0]}" "${targets[0]}" "${environments[0]}"); echo "$out"
    case "$out" in *MISMATCH*) ;; *) ok=0 ;; esac
    out=$(run_control "${scripts[0]}" "${arguments[0]}" "selftest-no-such-text" "${sources[0]}" "1" 's~THIS TEXT IS NOWHERE IN THE SOURCE~x~' "${targets[0]}" "${environments[0]}"); echo "$out"
    case "$out" in *"did not land"*) ;; *) ok=0 ;; esac
    out=$(run_control "${scripts[0]}" "${arguments[0]}" "selftest-text-found-twice" "${sources[0]}" "1" 's~;\n~; \n~' "${targets[0]}" "${environments[0]}"); echo "$out"
    case "$out" in *"did not land"*) ;; *) ok=0 ;; esac
else
    for i in "${!names[@]}"; do
        total=$((total + 1))
        run_control "${scripts[$i]}" "${arguments[$i]}" "${names[$i]}" "${sources[$i]}" "${predictions[$i]}" "${plants[$i]}" "${targets[$i]}" "${environments[$i]}" && matched=$((matched + 1))
    done
fi

restore
trap - EXIT
clean=1
for file in "${touched[@]:-}"; do
    [ -z "$file" ] && continue
    cmp -s "$root/$file" "$keep/$file" || { echo "NOT RESTORED: $file"; clean=0; }
done
[ $clean -eq 1 ] && forget
# shellcheck disable=SC2046
cmake --build "$root/$build" --parallel "$jobs" --target sashfold $(printf '%s\n' "${targets[@]}" | sort -u) > "$logs/restore.build.log" 2>&1 \
    || { echo "the restored tree did not build"; clean=0; }
if [ $self_test -eq 1 ]; then
    [ $ok -eq 1 ] && [ $clean -eq 1 ] && echo "RUNNER SELF-TEST: ok (a match, a mismatch, a plant that landed nowhere and one whose text is there more than once each told apart; source restored)" && exit 0
    echo "RUNNER SELF-TEST: FAILED"; exit 1
fi
echo "CONTROLS: $matched of $total matched; source $([ $clean -eq 1 ] && echo "restored byte for byte" || echo "NOT RESTORED")"
[ $matched -eq $total ] && [ $clean -eq 1 ]
