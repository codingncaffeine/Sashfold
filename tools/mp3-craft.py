#!/usr/bin/env python3
# Writes Layer III streams that use what no encoder at hand writes —
# intensity stereo (MPEG-1's and MPEG-2's), mixed blocks, every block type
# beside every other, preemphasis, scalefactor sharing between granules
# and every Huffman book — from a seeded random choice of each field, so
# that ffmpeg's decoding of them can be the truth for ours (test_mp3).
# The spectra are random lines, not music: what is checked is that two
# decoders read the same bits the same way.
#
#   tools/mp3-craft.py <out.mp3> <seed> <mpeg1|lsf|mpeg25> [frames]
import os, random, re, sys

out_path, seed, kind = sys.argv[1], int(sys.argv[2]), sys.argv[3]
frame_count = int(sys.argv[4]) if len(sys.argv) > 4 else 24
rng = random.Random(seed)
# For narrowing down a disagreement: the shapes and modes to choose among.
shapes = os.environ.get('CRAFT_SHAPES', 'long,start,short,stop,mixed').split(',')
modes = [int(m) for m in os.environ.get('CRAFT_MODES', '1,2,3,3').split(',')]

# The codebooks, as src/media/Mp3Data.cpp holds them.
data = open('src/media/Mp3Data.cpp').read()
books = {}
for m in re.finditer(r'book_(\d+)_entries\[\d+\] = \{(.*?)\};', data, re.S):
    entries = re.findall(r'\{ 0x([0-9a-f]+), (\d+), 0x([0-9a-f]+) \}', m.group(2))
    books[int(m.group(1))] = {int(v, 16): (int(l), int(c, 16)) for v, l, c in entries}
linbits = {}
for i, m in enumerate(re.finditer(r'\{ (?:book_\d+_entries|nullptr), \d+, (\d+), (\d+) \}', data)):
    linbits[i] = (int(m.group(1)), int(m.group(2)))

class Bits:
    def __init__(self):
        self.bits = []
    def put(self, value, count):
        for b in range(count - 1, -1, -1):
            self.bits.append((value >> b) & 1)
    def bytes(self):
        padded = self.bits + [0] * (-len(self.bits) % 8)
        return bytes(int(''.join(map(str, padded[i:i + 8])), 2) for i in range(0, len(padded), 8))

if kind == 'mpeg1':
    version_bits, rate_bits, bitrate_index, rate, lsf = 3, 0, 14, 44100, False  # 320 kb/s
    bands_l = [0, 4, 8, 12, 16, 20, 24, 30, 36, 44, 52, 62, 74, 90, 110, 134, 162, 196, 238, 288, 342, 418, 576]
    bands_s = [0, 4, 8, 12, 16, 22, 30, 40, 52, 66, 84, 106, 136, 192]
elif kind == 'lsf':
    version_bits, rate_bits, bitrate_index, rate, lsf = 2, 0, 14, 22050, True  # 160 kb/s
    bands_l = [0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576]
    bands_s = [0, 4, 8, 12, 18, 24, 32, 42, 56, 74, 100, 132, 174, 192]
else:
    version_bits, rate_bits, bitrate_index, rate, lsf = 0, 1, 14, 12000, True  # 160 kb/s, MPEG-2.5
    bands_l = [0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576]
    bands_s = [0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192]
bitrate = [0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320][bitrate_index] if not lsf else \
    [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160][bitrate_index]
frame_bytes = (72 if lsf else 144) * bitrate * 1000 // rate
granules = 1 if lsf else 2
side_bytes = 17 if lsf else 32
slen1 = [0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4]
slen2 = [0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3]
partitions = [
    [[6, 5, 5, 5], [9, 9, 9, 9], [6, 9, 9, 9]],
    [[6, 5, 7, 3], [9, 9, 12, 6], [6, 9, 12, 6]],
    [[11, 10, 0, 0], [18, 18, 0, 0], [15, 18, 0, 0]],
    [[7, 7, 7, 0], [12, 12, 12, 0], [6, 15, 12, 0]],
    [[6, 6, 6, 3], [12, 9, 9, 6], [6, 12, 9, 6]],
    [[8, 8, 5, 0], [15, 12, 9, 0], [6, 18, 9, 0]],
]
pair_books = [b for b in range(1, 32) if b in books]

def huffman_pair(bits, book, x, y):
    lb, xlen = linbits[book]
    cx, cy = min(abs(x), 15), min(abs(y), 15)
    length, code = books[book][(cx << 4) | cy]
    bits.put(code, length)
    if lb and cx == 15:
        bits.put(abs(x) - 15, lb)
    if x:
        bits.put(1 if x < 0 else 0, 1)
    if lb and cy == 15:
        bits.put(abs(y) - 15, lb)
    if y:
        bits.put(1 if y < 0 else 0, 1)

def random_value(book):
    lb, xlen = linbits[book]
    if lb and rng.random() < 0.15:
        return rng.choice([-1, 1]) * (15 + rng.randrange(min(1 << lb, 64)))
    return rng.choice([-1, 1]) * rng.randrange(min(xlen, 15 if lb else xlen))

# The window sequence the standard allows a channel (§2.4.2.2): a long or
# stop window is followed by a long or start window, a start window by
# short (or mixed) blocks, which a stop window ends; short and mixed blocks
# do not follow each other, as the two lowest subbands would change window
# without a start or stop between. Decoders differ on sequences that break
# it, which no encoder writes.
following = {'long': ['long', 'start'], 'stop': ['long', 'start'], 'start': ['short', 'mixed'],
    'short': ['short', 'stop'], 'mixed': ['mixed', 'stop']}
previous = ['long', 'long']

def granule(ch, gr, intensity_right, scfsi):
    """Returns (side fields, main data bits)."""
    g = {}
    allowed = [s for s in following[previous[ch]] if s in shapes] or following[previous[ch]][:1]
    shape = rng.choice(allowed)
    previous[ch] = shape
    g['ws'] = shape != 'long'
    g['block_type'] = {'long': 0, 'start': 1, 'short': 2, 'stop': 3, 'mixed': 2}[shape]
    g['mixed'] = shape == 'mixed'
    short = g['block_type'] == 2
    bits = Bits()
    # Scalefactors.
    if not lsf:
        g['sfc'] = rng.randrange(16)
        s1, s2 = slen1[g['sfc']], slen2[g['sfc']]
        def sf(n):
            v = rng.randrange(1 << n) if n else 0
            # A right channel's intensity position: mostly legal (below 7).
            if intensity_right and n >= 3:
                v = rng.randrange(8)
            return v
        if short:
            first = 0
            if g['mixed']:
                for _ in range(8):
                    bits.put(sf(s1), s1)
                first = 3
            for b in range(first, 12):
                for w in range(3):
                    n = s1 if b < 6 else s2
                    bits.put(sf(n), n)
        else:
            groups = [0, 6, 11, 16, 21]
            for part in range(4):
                if gr == 1 and scfsi[part]:
                    continue
                n = s1 if part < 2 else s2
                for b in range(groups[part], groups[part + 1]):
                    bits.put(sf(n), n)
        g['preflag'] = rng.random() < 0.3
    else:
        kindi = 1 if short and not g['mixed'] else 2 if g['mixed'] else 0
        if intensity_right:
            # Any of the three intensity ranges.
            r = rng.randrange(3)
            if r == 0:
                ic = rng.randrange(180)
                slen = [ic // 36, (ic % 36) // 6, (ic % 36) % 6, 0]
                rr = 3
            elif r == 1:
                ic = 180 + rng.randrange(64)
                q = ic - 180
                slen = [(q & 63) >> 4, (q & 15) >> 2, q & 3, 0]
                rr = 4
            else:
                ic = 244 + rng.randrange(12)
                q = ic - 244
                slen = [q // 3, q % 3, 0, 0]
                rr = 5
            g['sfc'] = (ic << 1) | rng.randrange(2)
        else:
            r = rng.randrange(3)
            if r == 0:
                c = rng.randrange(400)
                slen = [(c >> 4) // 5, (c >> 4) % 5, (c & 15) >> 2, c & 3]
                rr = 0
            elif r == 1:
                c = 400 + rng.randrange(100)
                q = c - 400
                slen = [(q >> 2) // 5, (q >> 2) % 5, q & 3, 0]
                rr = 1
            else:
                c = 500 + rng.randrange(12)
                q = c - 500
                slen = [q // 3, q % 3, 0, 0]
                rr = 2
            g['sfc'] = c
        fixed = os.environ.get('CRAFT_ISPOS')
        for part in range(4):
            n = slen[part]
            for _ in range(partitions[rr][kindi][part]):
                if n:
                    v = rng.randrange(1 << n)
                    if intensity_right and fixed is not None:
                        v = min(int(fixed), (1 << n) - 1)
                    bits.put(v, n)
        g['preflag'] = False
    part2 = len(bits.bits)
    # Lines: fewer on an intensity coded right channel, so that its upper
    # bands are left to intensity stereo.
    top = rng.randrange(20, 120) if intensity_right else rng.randrange(60, 250)
    g['big_values'] = top // 2
    if g['ws']:
        g['tables'] = [rng.choice(pair_books), rng.choice(pair_books)]
        region1 = 3 * bands_s[3] if short else bands_l[8]
        region2 = 576
        g['subblock_gain'] = [rng.randrange(8) for _ in range(3)]
    else:
        g['tables'] = [rng.choice(pair_books) for _ in range(3)]
        g['region0'] = rng.randrange(16)
        g['region1'] = rng.randrange(8)
        region1 = bands_l[min(g['region0'] + 1, 22)]
        region2 = bands_l[min(g['region0'] + g['region1'] + 2, 22)]
    for i in range(0, g['big_values'] * 2, 2):
        book = g['tables'][0 if i < region1 else 1 if i < region2 else 2]
        huffman_pair(bits, book, random_value(book), random_value(book))
    g['count1_table'] = rng.randrange(2)
    quads = 0 if intensity_right else rng.randrange(0, 12)
    for _ in range(quads):
        if g['big_values'] * 2 + 4 * (_ + 1) > 576:
            break
        value = rng.randrange(16)
        length, code = books[32 + g['count1_table']][value]
        bits.put(code, length)
        for b in (3, 2, 1, 0):
            if (value >> b) & 1:
                bits.put(rng.randrange(2), 1)
    g['part23'] = len(bits.bits)
    g['global_gain'] = rng.randrange(150, 190)
    g['scalefac_scale'] = rng.randrange(2)
    return g, bits

frames = bytearray()
for f in range(frame_count):
    mode_ext = rng.choice(modes)
    intensity = mode_ext & 1
    scfsi = [[rng.randrange(2) for _ in range(4)] for _ in range(2)] if not lsf else [[0] * 4] * 2
    side = Bits()
    main = Bits()
    gs = []
    for gr in range(granules):
        row = []
        for ch in range(2):
            g, bits = granule(ch, gr, intensity and ch == 1, scfsi[ch])
            # Scalefactor sharing needs long blocks in both granules; else off.
            row.append(g)
            main.bits += bits.bits
            if os.environ.get('CRAFT_VERBOSE'):
                print('frame %d gr %d ch %d %s%s' % (f, gr, ch, g['block_type'] if g['ws'] else 0, 'm' if g['mixed'] else ''), file=sys.stderr)
        gs.append(row)
        # Granule 1 shares granule 0's scalefactors only where those were long.
        if gr == 0 and not lsf:
            for ch in range(2):
                if row[ch]['ws'] and row[ch]['block_type'] == 2:
                    scfsi[ch] = [0] * 4
    # The side information.
    side.put(0, 8 if lsf else 9)  # main_data_begin: no reservoir
    side.put(0, 2 if lsf else 3)
    if not lsf:
        for ch in range(2):
            for b in range(4):
                side.put(scfsi[ch][b], 1)
    for gr in range(granules):
        for ch in range(2):
            g = gs[gr][ch]
            side.put(g['part23'], 12)
            side.put(g['big_values'], 9)
            side.put(g['global_gain'], 8)
            side.put(g['sfc'], 9 if lsf else 4)
            side.put(1 if g['ws'] else 0, 1)
            if g['ws']:
                side.put(g['block_type'], 2)
                side.put(1 if g['mixed'] else 0, 1)
                for t in g['tables']:
                    side.put(t, 5)
                for s in g['subblock_gain']:
                    side.put(s, 3)
            else:
                for t in g['tables']:
                    side.put(t, 5)
                side.put(g['region0'], 4)
                side.put(g['region1'], 3)
            if not lsf:
                side.put(1 if g['preflag'] else 0, 1)
            side.put(g['scalefac_scale'], 1)
            side.put(g['count1_table'], 1)
    header = bytes([0xFF, 0xE0 | (version_bits << 3) | (1 << 1) | 1, (bitrate_index << 4) | (rate_bits << 2), (1 << 6) | (mode_ext << 4)])
    body = side.bytes() + main.bytes()
    assert len(side.bytes()) == side_bytes
    room = frame_bytes - 4
    if len(body) > room:
        raise SystemExit('frame %d too long (%d > %d): another seed' % (f, len(body), room))
    frames += header + body + bytes(room - len(body))
open(out_path, 'wb').write(frames)
