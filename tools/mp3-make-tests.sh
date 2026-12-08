#!/usr/bin/env bash
# Writes the MP3 fixtures test_mp3 reads, with LAME as the independent
# writer and ffmpeg's decoder as the truth: half a second of a tone with
# pink noise (and clicks, which make LAME switch to short blocks) at each
# family of sampling rates — MPEG-1 (32, 44.1, 48 kHz), MPEG-2 (16, 22.05,
# 24 kHz) and MPEG-2.5 (8, 11.025, 12 kHz) — in stereo, joint stereo and
# mono, at constant and variable bit rates; beside each, ffmpeg's decoding
# as 32-bit floats ("<name>.f32", interleaved, the encoder's delay and
# padding already taken off by ffmpeg as its LAME tag says). Then three
# streams tools/mp3-craft.py writes with what LAME never uses — intensity
# stereo, mixed blocks, shared scalefactors — one for each family of rates.
#   tools/mp3-make-tests.sh <out-folder>   (from the repository's root)
set -euo pipefail
out="${1:?the out folder}"
mkdir -p "$out"
command -v ffmpeg >/dev/null || { echo "ffmpeg is needed" >&2; exit 2; }
command -v lame >/dev/null || { echo "lame is needed" >&2; exit 2; }
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# make <name> <rate> <channels> <lame options...>
make() {
    local name="$1" rate="$2" channels="$3"; shift 3
    local pan="pan=stereo|c0=c0+0.3*c1+c2|c1=0.5*c0+c1+0.7*c2"
    [ "$channels" = 1 ] && pan="pan=mono|c0=c0+0.5*c1+c2"
    ffmpeg -hide_banner -loglevel error -y \
        -f lavfi -i "sine=frequency=440:sample_rate=$rate:duration=0.5" \
        -f lavfi -i "anoisesrc=color=pink:sample_rate=$rate:duration=0.5:amplitude=0.3:seed=7" \
        -f lavfi -i "aevalsrc=if(lt(mod(t\,0.125)\,0.004)\,0.8*sin(2*PI*1800*t)\,0):s=$rate:d=0.5" \
        -filter_complex "[0:a][1:a][2:a]amerge=inputs=3,$pan[a]" -map "[a]" -c:a pcm_s16le "$tmp/$name.wav"
    lame --quiet "$@" "$tmp/$name.wav" "$out/$name.mp3"
    ffmpeg -hide_banner -loglevel error -y -i "$out/$name.mp3" -f f32le "$out/$name.f32"
}

make joint-44k 44100 2 -b 128 -m j
make stereo-48k 48000 2 -b 192 -m s
make mono-32k 32000 1 -b 64
make vbr-44k 44100 2 -V 2
make lsf-22k 22050 2 -b 64 -m j
make lsf-24k-mono 24000 1 -b 32 --resample 24
make lsf-16k 16000 2 -b 48 -m s
make mpeg25-11k 11025 2 -b 32 -m j
make mpeg25-12k-mono 12000 1 -b 24
make mpeg25-8k-mono 8000 1 -b 16
# AAC in ADTS (an .aac file): ffmpeg's encoder, stereo at 44.1 kHz and
# mono at 48 kHz, read by the same parser.
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "sine=frequency=440:sample_rate=44100:duration=0.5" \
    -f lavfi -i "anoisesrc=color=pink:sample_rate=44100:duration=0.5:amplitude=0.3:seed=7" \
    -filter_complex "[0:a][1:a]amerge=inputs=2,pan=stereo|c0=c0+0.3*c1|c1=0.5*c0+c1[a]" -map "[a]" \
    -c:a aac -b:a 128k -aac_pns 0 -f adts "$out/adts-44k.aac"
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "sine=frequency=330:sample_rate=48000:duration=0.5" \
    -c:a aac -b:a 64k -ac 1 -f adts "$out/adts-48k-mono.aac"
for name in adts-44k adts-48k-mono; do
    ffmpeg -hide_banner -loglevel error -y -i "$out/$name.aac" -f f32le "$out/$name.f32"
done
for family in mpeg1 lsf mpeg25; do
    python3 -I tools/mp3-craft.py "$out/crafted-$family.mp3" 11 "$family" 12
    ffmpeg -hide_banner -loglevel error -y -i "$out/crafted-$family.mp3" -f f32le "$out/crafted-$family.f32"
done
ls -la "$out"
