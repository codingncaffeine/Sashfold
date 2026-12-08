#!/usr/bin/env bash
# Writes the Ogg fixtures test_vorbis reads: half a second of a tone, pink
# noise and clicks (which make the encoder switch to short blocks) as
# Vorbis from the reference encoder (libvorbis) in stereo at 44.1 kHz,
# mono at 22.05 kHz and 5.1 at 48 kHz, and from ffmpeg's own Vorbis
# encoder (another writer, other setups); then Opus and FLAC in Ogg.
# Beside each, ffmpeg's decoding as 32-bit floats ("<name>.f32").
#   tools/ogg-make-tests.sh <out-folder>
set -euo pipefail
out="${1:?the out folder}"
mkdir -p "$out"
command -v ffmpeg >/dev/null || { echo "ffmpeg is needed" >&2; exit 2; }
source_of() { # <rate> <channels>
    local rate="$1" channels="$2" pan=""
    for ((c = 0; c < channels; c++)); do pan="$pan|c$c=$(awk "BEGIN{print 0.2+0.13*$c}")*c0+c1+c2"; done
    echo "-f lavfi -i sine=frequency=440:sample_rate=$rate:duration=0.5 -f lavfi -i anoisesrc=color=pink:sample_rate=$rate:duration=0.5:amplitude=0.3:seed=7 -f lavfi -i aevalsrc=if(lt(mod(t\,0.125)\,0.004)\,0.8*sin(2*PI*1800*t)\,0):s=$rate:d=0.5 -filter_complex [0:a][1:a][2:a]amerge=inputs=3,pan=${channels}c${pan}[a] -map [a]"
}
make() { # <name> <rate> <channels> <codec options...>
    local name="$1" rate="$2" channels="$3"; shift 3
    # shellcheck disable=SC2046
    ffmpeg -hide_banner -loglevel error -y $(source_of "$rate" "$channels") "$@" -f ogg "$out/$name.ogg"
    ffmpeg -hide_banner -loglevel error -y -i "$out/$name.ogg" -f f32le "$out/$name.f32"
}
make vorbis-44k 44100 2 -c:a libvorbis -q:a 4
make vorbis-22k-mono 22050 1 -c:a libvorbis -q:a 2
make vorbis-48k-6ch 48000 6 -c:a libvorbis -q:a 3
make vorbis-ffmpeg 44100 2 -c:a vorbis -strict experimental
make opus-48k 48000 2 -c:a libopus -b:a 96k
make flac-44k 44100 2 -c:a flac
ls -la "$out"
