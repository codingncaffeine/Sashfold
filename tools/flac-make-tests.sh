#!/usr/bin/env bash
# Writes the FLAC fixtures test_flac reads, with the reference encoder
# (flac) as the writer and the reference decoder as the truth: half a
# second each of 16-bit stereo at 44.1 kHz (mid/side, LPC), 24-bit stereo
# at 96 kHz at the highest setting, 8-bit mono at 8 kHz, 5.1 at 48 kHz,
# samples whose low bits are all zero (wasted bits), full-scale white noise
# (verbatim subframes and escaped partitions), and 192-sample blocks;
# beside each, `flac -d`'s samples as little-endian signed whole numbers of
# the stream's own width ("<name>.raw", interleaved); and the first stream
# again in MP4.
#   tools/flac-make-tests.sh <out-folder>
set -euo pipefail
out="${1:?the out folder}"
mkdir -p "$out"
command -v ffmpeg >/dev/null || { echo "ffmpeg is needed" >&2; exit 2; }
command -v flac >/dev/null || { echo "flac is needed" >&2; exit 2; }
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

music() { # <rate> <channels> <sample format> <out.wav> [filter]
    local rate="$1" channels="$2" format="$3" wav="$4" extra="${5:-}"
    ffmpeg -hide_banner -loglevel error -y \
        -f lavfi -i "sine=frequency=440:sample_rate=$rate:duration=0.5" \
        -f lavfi -i "anoisesrc=color=pink:sample_rate=$rate:duration=0.5:amplitude=0.3:seed=7" \
        -filter_complex "[0:a][1:a]amerge=inputs=2,pan=${channels}c|c0=c0+0.3*c1$(for ((c = 1; c < channels; c++)); do echo -n "|c$c=$(awk "BEGIN{print 0.2+0.1*$c}")*c0+c1"; done)${extra}[a]" \
        -map "[a]" -c:a "$format" "$wav"
}
make() { # <name> <wav> <flac options...>
    local name="$1" wav="$2"; shift 2
    flac --silent --force "$@" -o "$out/$name.flac" "$wav"
    flac --silent --force -d --force-raw-format --endian=little --sign=signed -o "$out/$name.raw" "$out/$name.flac"
}

music 44100 2 pcm_s16le "$tmp/a.wav"; make stereo16-44k "$tmp/a.wav" -5
music 96000 2 pcm_s24le "$tmp/b.wav"; make hires24-96k "$tmp/b.wav" -8
music 8000 1 pcm_u8 "$tmp/c.wav"; make mono8-8k "$tmp/c.wav" -5
music 48000 6 pcm_s16le "$tmp/d.wav"; make surround6-48k "$tmp/d.wav" -5
# 16-bit samples with their four low bits zero: wasted bits.
music 44100 2 pcm_s16le "$tmp/e.wav" ",volume=0.5"
ffmpeg -hide_banner -loglevel error -y -i "$tmp/e.wav" -af "aformat=s16,acrusher=bits=12:mode=lin:mix=1:aa=0" -c:a pcm_s16le "$tmp/e2.wav"
make wasted-bits "$tmp/e2.wav" -5
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "anoisesrc=color=white:sample_rate=44100:duration=0.5:amplitude=1:seed=3" -ac 2 -c:a pcm_s16le "$tmp/f.wav"
make white-noise "$tmp/f.wav" -5
make small-blocks "$tmp/a.wav" -5 --blocksize=192
# The first stream in MP4, as ffmpeg muxes it (a dfLa box).
ffmpeg -hide_banner -loglevel error -y -i "$out/stereo16-44k.flac" -c:a copy -f mp4 "$out/stereo16-44k.mp4"
ls -la "$out"
