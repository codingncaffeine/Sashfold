#!/bin/bash
# Builds tools/glsl-exec.cpp and runs it over the shader pairs of
# tests/glsl/exec-*.txt: each pair drawn by the engine's compiler through
# Vulkan and by a real OpenGL ES, and the pictures compared.
#
#   tools/glsl-exec.sh [work folder] [WebGL/sdk/tests] [glsl-exec options]
#
# Given the Khronos WebGL conformance suite, the dEQP shader cases in it
# that are meant to run are drawn and compared as well (tools/glsl-corpus.py
# writes them as bundles: each once with its work in the fragment shader
# and once with it in the vertex shader).
#
# Everything runs on the CPU and off the desktop: Vulkan on lavapipe with
# the validation layer on, OpenGL ES on llvmpipe through a surfaceless EGL
# display. A developer's check; nothing in the build runs it. It needs
# g++, the Vulkan, EGL and OpenGL ES 3 headers, Mesa's lavapipe and
# llvmpipe, and (unless GLSL_EXEC_NO_VALIDATION=1) the Khronos validation
# layer.
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
work=${1:-$root/build/glsl-exec}
[ $# -gt 0 ] && shift
suite=
if [ -d "$1" ]; then
    suite=$1
    shift
fi
mkdir -p "$work/obj" "$work/dump"
jobs=${GLSL_EXEC_JOBS:-$(( $(nproc --all) / 4 ))}
[ "$jobs" -lt 1 ] && jobs=1

flags="-std=c++23 -O1 -I$root/src"
sources="$root/src/gpu/Spirv.cpp $root/src/gpu/vulkan/Device.cpp $(ls "$root"/src/gpu/glsl/*.cpp) $root/tools/glsl-exec.cpp"
objects=""
for source in $sources; do
    object="$work/obj/$(basename "$source" .cpp).o"
    objects="$objects $object"
    if [ ! -f "$object" ] || [ "$source" -nt "$object" ] || [ -n "$(find "$root/src/gpu" -name '*.h' -newer "$object" | head -1)" ]; then
        echo "$source"
    fi
done | xargs -r -P "$jobs" -I{} sh -c "g++ $flags -c {} -o $work/obj/\$(basename {} .cpp).o"
objects=$(for source in $sources; do echo "$work/obj/$(basename "$source" .cpp).o"; done)
g++ $objects -o "$work/glsl-exec" -lEGL -lGLESv2 -ldl

# No display, no GPU: both APIs on Mesa's CPU implementations.
unset DISPLAY WAYLAND_DISPLAY
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json
export VK_LOADER_LAYERS_DISABLE='~implicit~'
if [ -z "$GLSL_EXEC_NO_VALIDATION" ]; then
    export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
fi
export __EGL_VENDOR_LIBRARY_FILENAMES=/usr/share/glvnd/egl_vendor.d/50_mesa.json
export LIBGL_ALWAYS_SOFTWARE=1
export GALLIUM_DRIVER=llvmpipe
export EGL_PLATFORM=surfaceless
export LP_NUM_THREADS=$jobs

bundles=$(ls "$root"/tests/glsl/exec-*.txt)
status=0
"$work/glsl-exec" --dump "$work/dump" "$@" $bundles || status=1
if [ -n "$suite" ]; then
    python3 "$root/tools/glsl-corpus.py" --cts "$suite" --deqp-bundles "$work/deqp"
    for bundle in "$work"/deqp/exec-deqp-*.txt; do
        # A case the reference itself refuses is no comparison: those are
        # listed, and only a picture that differs fails the run.
        "$work/glsl-exec" --dump "$work/dump" "$@" "$bundle" > "$bundle.log" 2>&1 || true
        tail -1 "$bundle.log"
        grep -c '^FAIL.*channels differ' "$bundle.log" > /dev/null && { grep '^FAIL.*channels differ' "$bundle.log"; status=1; }
        echo "$(grep -A1 '^FAIL' "$bundle.log" | grep -c 'OpenGL ES') of those that do not match are refused by OpenGL ES itself"
    done
fi
exit $status
