#!/bin/bash
# Hands every SPIR-V module the shading language compiler's tests make to
# spirv-val: the unit test's (tests/test_glsl.cpp, which writes them out
# when SASHFOLD_GLSL_DUMP is set), the shader pairs of tests/glsl/*.txt
# and, when the Khronos WebGL conformance suite is at hand, every shader of
# it that compiles, linked with a partner made for it.
#
#   tools/glsl-validate.sh [work folder] [WebGL/sdk/tests]
#
# With the suite it also holds the compiler's accept/reject verdicts
# against glslangValidator's (tools/glsl-corpus.py; <work>/corpus/report.tsv
# has every shader's two verdicts), and feeds the compiler the suite's
# shaders garbled, built with the address and undefined-behavior
# sanitizers. A developer's check: nothing in the build runs it. It needs
# g++, spirv-val and, for the suite, python3 and glslangValidator.
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
work=${1:-$root/build/glsl-validate}
suite=$2
jobs=${GLSL_JOBS:-$(( $(nproc --all) / 4 ))}
[ "$jobs" -lt 1 ] && jobs=1
mkdir -p "$work/obj"
rm -rf "$work/modules" "$work/pairs"
mkdir -p "$work/modules/test" "$work/modules/pairs" "$work/modules/suite" "$work/pairs"

flags="-std=c++23 -O1 -I$root/src -I$root/tests"
sources="$root/src/gpu/Spirv.cpp $(ls "$root"/src/gpu/glsl/*.cpp) $root/tests/test_glsl.cpp $root/tools/glsl-probe.cpp"
for source in $sources; do
    object="$work/obj/$(basename "$source" .cpp).o"
    if [ ! -f "$object" ] || [ "$source" -nt "$object" ] || [ -n "$(find "$root/src/gpu" "$root/tests/Test.h" "$root/tools/glsl-bundle.h" -name '*.h' -newer "$object" | head -1)" ]; then
        echo "$source"
    fi
done | xargs -r -P "$jobs" -I{} sh -c "g++ $flags -c {} -o $work/obj/\$(basename {} .cpp).o"
library=$(for source in "$root/src/gpu/Spirv.cpp" "$root"/src/gpu/glsl/*.cpp; do echo "$work/obj/$(basename "$source" .cpp).o"; done)
g++ $library "$work/obj/test_glsl.o" -o "$work/test_glsl"
g++ $library "$work/obj/glsl-probe.o" -o "$work/glsl-probe"

# The unit test's own programs.
SASHFOLD_GLSL_DUMP="$work/modules/test" "$work/test_glsl"

# The bundles' pairs.
"$work/glsl-probe" export "$work/pairs" "$root"/tests/glsl/*.txt
linked=0
for vertex in "$work"/pairs/*.vert; do
    name=$(basename "$vertex" .vert)
    if "$work/glsl-probe" link "$vertex" "${vertex%.vert}.frag" "$work/modules/pairs/$name" > "$work/pairs/$name.log" 2>&1; then
        linked=$((linked + 1))
    else
        echo "did not link: $name"
        head -3 "$work/pairs/$name.log"
    fi
done
echo "$linked of $(ls "$work"/pairs/*.vert | wc -l) shader pairs linked"

# The conformance suite's shaders.
if [ -n "$suite" ]; then
    python3 "$root/tools/glsl-corpus.py" --cts "$suite" --work "$work/corpus" --probe "$work/glsl-probe" --extra "$work/pairs" --jobs "$jobs"
    tail -n +2 "$work/corpus/report.tsv" | awk -F'\t' '{ stage = ($2 ~ /\.vert$/) ? "v" : "f"; if ($3 ~ /^(conformance2\/|deqp\/data\/gles3)/) stage = toupper(stage); print stage " " $2 }' > "$work/corpus/feed.txt"
    "$work/glsl-probe" batch-link "$work/modules/suite" < "$work/corpus/feed.txt" | tail -1

    # The same shaders garbled, through a build with the address and
    # undefined-behavior sanitizers: nothing may crash or hang, and what
    # still links is validated with the rest.
    mkdir -p "$work/obj-san" "$work/modules/garbled"
    for source in "$root/src/gpu/Spirv.cpp" "$root"/src/gpu/glsl/*.cpp "$root/tools/glsl-probe.cpp"; do
        object="$work/obj-san/$(basename "$source" .cpp).o"
        if [ ! -f "$object" ] || [ "$source" -nt "$object" ] || [ -n "$(find "$root/src/gpu" "$root/tools/glsl-bundle.h" -name '*.h' -newer "$object" | head -1)" ]; then
            echo "$source"
        fi
    done | xargs -r -P "$jobs" -I{} sh -c "g++ $flags -g -fsanitize=address,undefined -fno-omit-frame-pointer -c {} -o $work/obj-san/\$(basename {} .cpp).o"
    g++ -fsanitize=address,undefined "$work"/obj-san/*.o -o "$work/glsl-probe-san"
    "$work/glsl-probe-san" fuzz "${GLSL_FUZZ_ROUNDS:-16}" "$work/modules/garbled" < "$work/corpus/feed.txt" 2> "$work/sanitizers.log"
    if [ -s "$work/sanitizers.log" ]; then
        echo "the sanitizers had something to say:"
        head -20 "$work/sanitizers.log"
        exit 1
    fi
fi

find "$work/modules" -name '*.spv' | xargs -r -P "$jobs" -I{} sh -c 'spirv-val --target-env vulkan1.0 {} > {}.log 2>&1 || echo {}' > "$work/invalid.txt"
total=$(find "$work/modules" -name '*.spv' | wc -l)
invalid=$(wc -l < "$work/invalid.txt")
echo "$total modules, $invalid of them refused by spirv-val"
if [ "$invalid" -ne 0 ]; then
    head -5 "$work/invalid.txt" | while read -r module; do echo "$module"; head -2 "$module.log"; done
    exit 1
fi
