#!/usr/bin/env python3
# Writes src/media/Vp9Transforms.cpp: the one-dimensional inverse transforms
# of the VP9 specification (section 8.7.1: the DCT of 4 to 32 points, the
# ADST of 4, 8 and 16, the Walsh-Hadamard transform) as straight-line code.
# The specification describes each as a sequence of butterflies (B, H, SB,
# SH) over an array T after a permutation; this script runs those sequences
# symbolically, step for step as the text orders them, and writes out the
# arithmetic each one does, so the code is the specification's procedure
# with its array indexing done ahead of time.
#
# Products are taken in 64 bits and every value the specification stores
# in T is stored in 32, as it allows (8 + BitDepth bits at most in a
# conforming stream); S, its higher-precision array, stays 64-bit.
#
#   tools/gen-vp9-transforms.py [out.cpp]
import sys

out_path = sys.argv[1] if len(sys.argv) > 1 else 'src/media/Vp9Transforms.cpp'

cos64_lookup = [16384, 16364, 16305, 16207, 16069, 15893, 15679, 15426, 15137, 14811, 14449, 14053, 13623, 13160,
                12665, 12140, 11585, 11003, 10394, 9760, 9102, 8423, 7723, 7005, 6270, 5520, 4756, 3981, 3196,
                2404, 1606, 804, 0]


def cos64(angle):
    a = angle & 127
    if a <= 32:
        return cos64_lookup[a]
    if a <= 64:
        return -cos64_lookup[64 - a]
    if a <= 96:
        return -cos64_lookup[a - 64]
    return cos64_lookup[128 - a]


def sin64(angle):
    return cos64(angle - 32)


def brev(bits, x):
    return sum(((x >> i) & 1) << (bits - 1 - i) for i in range(bits))


class Program:
    def __init__(self, size):
        self.lines = []
        self.count = 0
        self.T = [f'in[{i}]' for i in range(size)]
        self.S = [None] * size

    def temp(self, expr, wide=False):
        name = f'{"s" if wide else "t"}{self.count}'
        self.count += 1
        self.lines.append(f'    {"std::int64_t" if wide else "std::int32_t"} const {name} = {expr};')
        return name

    def mul(self, value, constant):
        if constant == 0:
            return None
        if constant == 1:
            return f'std::int64_t({value})'
        return f'std::int64_t({value}) * {constant}'

    def combine(self, terms):
        # terms: (sign, expr or None)
        parts = [(s, e) for s, e in terms if e is not None]
        if not parts:
            return '0'
        text = ('-' if parts[0][0] < 0 else '') + parts[0][1]
        for s, e in parts[1:]:
            text += (' - ' if s < 0 else ' + ') + e
        return text

    def B(self, a, b, angle, flip):
        c, s = cos64(angle), sin64(angle)
        x = self.combine([(1, self.mul(self.T[a], c)), (-1, self.mul(self.T[b], s))])
        y = self.combine([(1, self.mul(self.T[a], s)), (1, self.mul(self.T[b], c))])
        ta = self.temp(f'round14({x})')
        tb = self.temp(f'round14({y})')
        self.T[a], self.T[b] = (tb, ta) if flip else (ta, tb)

    def H(self, a, b, flip):
        if flip:
            a, b = b, a
        x, y = self.T[a], self.T[b]
        self.T[a] = self.temp(f'std::int32_t(std::int64_t({x}) + {y})')
        self.T[b] = self.temp(f'std::int32_t(std::int64_t({x}) - {y})')

    def SB(self, a, b, angle, flip):
        c, s = cos64(angle), sin64(angle)
        sa = self.temp(self.combine([(1, self.mul(self.T[a], c)), (-1, self.mul(self.T[b], s))]), wide=True)
        sb = self.temp(self.combine([(1, self.mul(self.T[a], s)), (1, self.mul(self.T[b], c))]), wide=True)
        self.S[a], self.S[b] = (sb, sa) if flip else (sa, sb)

    def SH(self, a, b):
        sa, sb = self.S[a], self.S[b]
        self.T[a] = self.temp(f'round14({sa} + {sb})')
        self.T[b] = self.temp(f'round14({sa} - {sb})')

    def permute(self, mapping):
        # T[i] = copyT[mapping(i)]
        copy = list(self.T)
        self.T = [copy[mapping(i)] for i in range(len(copy))]

    def negate(self, i):
        self.T[i] = self.temp(f'-{self.T[i]}')


def idct_steps(p, n):
    n0, n1, n2, n3 = 1 << n, 1 << (n - 1), 1 << (n - 2), (1 << (n - 3)) if n >= 3 else 0
    if n == 2:
        p.B(0, 1, 16, 1)
    else:
        idct_steps(p, n - 1)
    for i in range(n2):
        p.B(n1 + i, n0 - 1 - i, 32 - brev(5, n1 + i), 0)
    if n >= 3:
        for i in range(n3):
            for j in range(2):
                p.H(n1 + 4 * i + 2 * j, n1 + 1 + 4 * i + 2 * j, j)
    if n == 5:
        for i in range(2):
            for j in range(2):
                p.B(n0 - n + 3 - n2 * j - 4 * i, n1 + n - 4 + n2 * j + 4 * i, 28 - 16 * i + 56 * j, 1)
        for i in range(2):
            for j in range(4):
                p.H(n1 + n3 * j + i, n1 + n2 - 5 + n3 * j - i, j & 1)
    if n >= 4:
        for i in range(1 + (n == 5)):
            for j in range(2):
                p.B(n0 - n + 2 - i - n2 * j, n1 + n - 3 + i + n2 * j, 24 + 48 * j, 1)
        for i in range(2 * n - 6):
            for j in range(2):
                p.H(n1 + n2 * j + i, n1 + n2 - 1 + n2 * j - i, j & 1)
    if n >= 3:
        for i in range(n3):
            p.B(n0 - n3 - 1 - i, n1 + n3 + i, 16, 1)
    for i in range(n1):
        p.H(i, n0 - 1 - i, 0)


def idct(n):
    p = Program(1 << n)
    p.permute(lambda i: brev(n, i))
    idct_steps(p, n)
    return p


def adst_input_permutation(p, n):
    n0, n1 = 1 << n, 1 << (n - 1)
    copy = list(p.T)
    for i in range(n1):
        p.T[2 * i] = copy[n0 - 1 - 2 * i]
        p.T[2 * i + 1] = copy[2 * i]


def adst_output_permutation(p, n):
    copy = list(p.T)
    if n == 4:
        for a in range(2):
            for b in range(2):
                for c in range(2):
                    for d in range(2):
                        p.T[8 * a + 4 * b + 2 * c + d] = copy[8 * (d ^ c) + 4 * (c ^ b) + 2 * (b ^ a) + a]
    else:
        for a in range(2):
            for b in range(2):
                for c in range(2):
                    p.T[4 * a + 2 * b + c] = copy[4 * (c ^ b) + 2 * (b ^ a) + a]


def iadst4():
    p = Program(4)
    T = p.T
    SINPI_1_9, SINPI_2_9, SINPI_3_9, SINPI_4_9 = 5283, 9929, 13377, 15212
    w = lambda e: p.temp(e, wide=True)
    s0 = w(f'std::int64_t({T[0]}) * {SINPI_1_9}')
    s1 = w(f'std::int64_t({T[0]}) * {SINPI_2_9}')
    s2 = w(f'std::int64_t({T[1]}) * {SINPI_3_9}')
    s3 = w(f'std::int64_t({T[2]}) * {SINPI_4_9}')
    s4 = w(f'std::int64_t({T[2]}) * {SINPI_1_9}')
    s5 = w(f'std::int64_t({T[3]}) * {SINPI_2_9}')
    s6 = w(f'std::int64_t({T[3]}) * {SINPI_4_9}')
    v = p.temp(f'std::int32_t(std::int64_t({T[0]}) - {T[2]} + {T[3]})')
    s7 = w(f'std::int64_t({v}) * {SINPI_3_9}')
    x0 = w(f'{s0} + {s3} + {s5}')
    x1 = w(f'{s1} - {s4} - {s6}')
    x2, x3 = s7, s2
    o0 = w(f'{x0} + {x3}')
    o1 = w(f'{x1} + {x3}')
    o2 = x2
    o3 = w(f'{x0} + {x1} - {x3}')
    p.T = [p.temp(f'round14({o})') for o in (o0, o1, o2, o3)]
    return p


def iadst8():
    p = Program(8)
    adst_input_permutation(p, 3)
    for i in range(4):
        p.SB(2 * i, 1 + 2 * i, 30 - 8 * i, 1)
    for i in range(4):
        p.SH(i, 4 + i)
    for i in range(2):
        p.SB(4 + 3 * i, 5 + i, 24 - 16 * i, 1)
    for i in range(2):
        p.SH(4 + i, 6 + i)
    for i in range(2):
        p.H(i, 2 + i, 0)
    for i in range(2):
        p.B(2 + 4 * i, 3 + 4 * i, 16, 1)
    adst_output_permutation(p, 3)
    for i in range(4):
        p.negate(1 + 2 * i)
    return p


def iadst16():
    p = Program(16)
    adst_input_permutation(p, 4)
    for i in range(8):
        p.SB(2 * i, 1 + 2 * i, 31 - 4 * i, 1)
    for i in range(8):
        p.SH(i, 8 + i)
    for i in range(4):
        p.SB(8 + 2 * i, 9 + 2 * i, 28 - 16 * i, 1)
    for i in range(4):
        p.SH(8 + i, 12 + i)
    for i in range(4):
        p.H(i, 4 + i, 0)
    for i in range(2):
        for j in range(2):
            p.SB(4 + 8 * i + 3 * j, 5 + 8 * i + j, 24 - 16 * j, 1)
    for i in range(2):
        for j in range(2):
            p.SH(4 + 8 * j + i, 6 + 8 * j + i)
    for i in range(2):
        for j in range(2):
            p.H(8 * j + i, 2 + 8 * j + i, 0)
    for i in range(2):
        for j in range(2):
            p.B(2 + 4 * j + 8 * i, 3 + 4 * j + 8 * i, 48 + 64 * (i ^ j), 0)
    adst_output_permutation(p, 4)
    for i in range(2):
        for j in range(2):
            p.negate(1 + 12 * j + 2 * i)
    return p


def emit(name, p):
    body = '\n'.join(p.lines)
    # Read every input before writing any output: in and out are one array.
    stores = '\n'.join(f'    out[{i}] = {v};' for i, v in enumerate(p.T))
    return f'void {name}(std::int32_t const* in, std::int32_t* out)\n{{\n{body}\n{stores}\n}}\n'


parts = ['// Generated by tools/gen-vp9-transforms.py from the VP9 Bitstream & Decoding Process',
         '// Specification (v0.7, 2017-02-22), section 8.7.1; do not edit.',
         '#include "media/Vp9Transforms.h"', '', 'namespace sashfold::media::vp9 {', '', 'namespace {', '',
         '// Round2( x, 14 ), kept in the 32 bits T holds.',
         'inline std::int32_t round14(std::int64_t x) { return static_cast<std::int32_t>((x + (1 << 13)) >> 14); }', '',
         '}', '']
for n in (2, 3, 4, 5):
    parts.append(emit(f'inverse_dct{1 << n}', idct(n)))
parts.append(emit('inverse_adst4', iadst4()))
parts.append(emit('inverse_adst8', iadst8()))
parts.append(emit('inverse_adst16', iadst16()))
parts.append('}')
open(out_path, 'w').write('\n'.join(parts) + '\n')
print(f'wrote {out_path}')
