#!/usr/bin/env bash
# Writes the H.264 fixtures test_h264 decodes beside the MP4 ones: short
# clips from x264 (through ffmpeg) that between them use every tool of
# the profiles the web serves — CAVLC and CABAC, the 8x8 transform with
# each coder, every partition down to 4x4, spatial and temporal direct,
# several references and B-pyramids, multiple slices, scaling matrices,
# the deblocking filter's offsets and its absence, constrained intra
# prediction, a size that is not a whole number of macroblocks (cropping),
# intra-only pictures, and motion that reaches past the picture's edges.
# Beside each "<name>.mp4", "<name>.pictures": the SHA-256 of each picture
# as ffmpeg decodes it (Y, Cb, Cr planes), in presentation order.
#   tools/h264-make-tests.sh <out-folder>
set -euo pipefail
out="${1:?the out folder}"
mkdir -p "$out"
command -v ffmpeg >/dev/null || { echo "ffmpeg is needed" >&2; exit 2; }

make() {
    local name="$1" size="$2"; shift 2
    local w="${size%x*}" h="${size#*x}"
    # INPUT: the source; interlaced clips weave two moments into each frame.
    local input="${INPUT:-testsrc2=size=$size:rate=24:duration=1}"
    # PIX: the pixel format coded and compared (yuv420p unless said).
    local pix="${PIX:-yuv420p}"
    ffmpeg -hide_banner -loglevel error -y -f lavfi -i "$input" "$@" -an -pix_fmt "$pix" "$out/$name.mp4"
    ffmpeg -hide_banner -loglevel error -i "$out/$name.mp4" -an -fps_mode passthrough -f rawvideo -pix_fmt "$pix" - \
        | python3 -I -c '
import hashlib, sys
w, h, pix = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
sample = 2 if pix.endswith("le") else 1
if pix.startswith("gray"):
    chroma = 0
elif pix.startswith("yuv444"):
    chroma = w * h
elif pix.startswith("yuv422"):
    chroma = ((w + 1) // 2) * h
else:
    chroma = ((w + 1) // 2) * ((h + 1) // 2)
size = (w * h + 2 * chroma) * sample
data = sys.stdin.buffer.read()
for i in range(len(data) // size):
    print(hashlib.sha256(data[i * size:(i + 1) * size]).hexdigest())
' "$w" "$h" "$pix" > "$out/$name.pictures"
}

x264=(-c:v libx264 -crf 30 -g 12)
make cavlc-baseline 176x96 "${x264[@]}" -profile:v baseline -x264-params "ref=3"
# frame_num wrapping around (at 16) with several references held: slices
# that begin with the list as the standard orders it, and slices that
# reorder it; and sixteen references held while pictures nothing refers to
# are decoded.
INPUT="testsrc2=size=176x96:rate=24:duration=2" make wrap-in-order 176x96 -c:v libx264 -crf 30 -g 250 -profile:v baseline -x264-params "ref=4:scenecut=0"
INPUT="testsrc2=size=176x96:rate=24:duration=2" make wrap-reordered 176x96 -c:v libx264 -crf 30 -g 250 -bf 2 -x264-params "ref=4:weightp=2:b-pyramid=normal:scenecut=0"
INPUT="testsrc2=size=176x96:rate=24:duration=2" make refs-sixteen 176x96 -c:v libx264 -crf 30 -g 250 -bf 3 -x264-params "ref=16:scenecut=0"
make cavlc-high 176x96 "${x264[@]}" -bf 2 -x264-params "cabac=0:8x8dct=1:ref=2"
make temporal-direct 176x96 "${x264[@]}" -bf 3 -x264-params "direct=temporal:b-pyramid=none:ref=2"
make temporal-direct-cavlc 176x96 "${x264[@]}" -bf 2 -x264-params "direct=temporal:cabac=0"
make partitions-all 176x96 "${x264[@]}" -bf 2 -x264-params "partitions=all:subme=7:ref=3:8x8dct=0"
make partitions-all-8x8 176x96 "${x264[@]}" -bf 2 -x264-params "partitions=all:subme=7:ref=3:direct=auto"
make slices 176x96 "${x264[@]}" -bf 2 -x264-params "slices=4"
make scaling-matrix 176x96 "${x264[@]}" -bf 2 -x264-params "cqm=jvt"
make deblock-offsets 176x96 "${x264[@]}" -bf 2 -x264-params "deblock=-3,2"
make no-deblock 176x96 "${x264[@]}" -bf 2 -x264-params "no-deblock=1"
make constrained-intra 176x96 "${x264[@]}" -bf 0 -x264-params "constrained-intra=1"
make cropped 170x98 "${x264[@]}" -bf 2
make intra-only 176x96 -c:v libx264 -crf 24 -g 1 -x264-params "keyint=1"
make edges 176x96 "${x264[@]}" -bf 2 -vf "scroll=h=0.05:v=0.03" -x264-params "me=umh:merange=32"
make low-qp 176x96 -c:v libx264 -crf 6 -g 12 -bf 2
# Interlaced: MBAFF frames (x264 codes no field pictures), each macroblock
# pair frame or field as x264 chooses. The source is woven from 48 pictures
# a second (each frame's fields a moment apart, as a camera's are), else
# x264 finds every pair best coded as frames.
woven() { INPUT="testsrc2=size=$2:rate=48:duration=1" make "$@" -vf "interlace=scan=${field_order:-tff}"; }
woven mbaff-cabac 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:tff=1"
woven mbaff-cavlc 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:tff=1:cabac=0"
woven mbaff-slices 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:tff=1:slices=4"
woven mbaff-temporal 176x96 "${x264[@]}" -bf 3 -x264-params "interlaced=1:tff=1:direct=temporal:b-pyramid=none:ref=2"
woven mbaff-8x8-cavlc 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:tff=1:cabac=0:8x8dct=1:partitions=all:ref=3"
woven mbaff-partitions 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:tff=1:partitions=all:subme=7:ref=3:direct=auto"
field_order=bff woven mbaff-bottom-first 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:bff=1"
# High 10: 10-bit samples through every stage, with each coder, the 8x8
# transform on and off, B pictures, explicit weights (a fade) and MBAFF.
PIX=yuv420p10le make hi10-cabac 176x96 "${x264[@]}" -bf 2 -x264-params "8x8dct=1:ref=2"
PIX=yuv420p10le make hi10-cavlc 176x96 "${x264[@]}" -bf 2 -x264-params "cabac=0:8x8dct=0:partitions=all:subme=7"
PIX=yuv420p10le make hi10-weighted 176x96 "${x264[@]}" -bf 2 -vf "fade=in:0:20" -x264-params "weightp=2:weightb=1:ref=3"
PIX=yuv420p10le make hi10-low-qp 176x96 -c:v libx264 -crf 2 -g 12 -bf 2 -x264-params "deblock=-2,-1"
PIX=yuv420p10le woven hi10-mbaff 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:tff=1"
# High 4:2:2: its 2x4 chroma DC, chroma prediction and vectors, and the
# filtering of its taller chroma, at 8 and 10 bits, with each coder.
PIX=yuv422p make hi422-cabac 176x96 "${x264[@]}" -bf 2 -x264-params "8x8dct=1:ref=2"
PIX=yuv422p make hi422-cavlc 176x96 "${x264[@]}" -bf 2 -x264-params "cabac=0:8x8dct=0:partitions=all:subme=7"
PIX=yuv422p10le make hi422-10-weighted 176x96 "${x264[@]}" -bf 2 -vf "fade=in:0:20" -x264-params "weightp=2:ref=3:8x8dct=1"
PIX=yuv422p10le make hi422-10-intra 176x96 -c:v libx264 -crf 12 -g 1 -x264-params "keyint=1:cabac=0"
PIX=yuv422p10le woven hi422-10-mbaff 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:tff=1"
PIX=yuv422p woven hi422-mbaff-cavlc 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:tff=1:cabac=0:8x8dct=1"
# High 4:4:4 Predictive: Cb and Cr coded as luma is (CABAC's categories 6
# to 13, the 8x8 transform on chroma, luma prediction and interpolation),
# the lossless transform bypass (-qp 0, with its intra residual sums), in
# 4:4:4, 4:2:0 and at 10 bits. (Monochrome is held to the conformance
# streams HPCVMOLQ_BRCM_B and HPCAMOLQ_BRCM_B: libx264 through ffmpeg
# codes no 4:0:0.)
PIX=yuv444p make hi444-cabac 176x96 "${x264[@]}" -bf 2 -x264-params "8x8dct=1:ref=2"
PIX=yuv444p make hi444-cavlc 176x96 "${x264[@]}" -bf 2 -x264-params "cabac=0:8x8dct=0:partitions=all:subme=7"
PIX=yuv444p10le make hi444-10-weighted 176x96 "${x264[@]}" -bf 2 -vf "fade=in:0:20" -x264-params "weightp=2:ref=3:8x8dct=1"
PIX=yuv444p make hi444-intra-cavlc 176x96 -c:v libx264 -crf 14 -g 1 -x264-params "keyint=1:cabac=0:8x8dct=1"
PIX=yuv444p10le woven hi444-10-mbaff 176x96 "${x264[@]}" -bf 2 -x264-params "interlaced=1:tff=1"
PIX=yuv444p make lossless-444 176x96 -c:v libx264 -qp 0 -g 12 -bf 2
PIX=yuv444p make lossless-444-cavlc 176x96 -c:v libx264 -qp 0 -g 12 -bf 0 -x264-params "cabac=0:8x8dct=1"
PIX=yuv420p make lossless-420 176x96 -c:v libx264 -qp 0 -g 12 -bf 2
PIX=yuv420p10le make lossless-420-10 176x96 -c:v libx264 -qp 0 -g 12 -bf 2
ls -la "$out"
