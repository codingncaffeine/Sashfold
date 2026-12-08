#!/usr/bin/env python3
# Writes src/media/Vp9Data.cpp: the constant tables of the VP9 Bitstream &
# Decoding Process Specification (v0.7, 2017-02-22, published by the WebM
# project as a free PDF): the default probabilities (section 10.5), the
# scans, bands and the Pareto table (10.1 to 10.3), the quantizer steps, the
# interpolation filters, the cosine table, the motion vector search
# positions and the smaller lookups the syntax sections define where they
# use them. Each table is read from the PDF's text as the specification
# prints it, its symbolic entries (BLOCK_8X8, ADST_DCT, ...) resolved by the
# values section 3 and section 7 give them, and its count checked against
# the dimensions it declares.
#
#   tools/gen-vp9-tables.py <vp9 spec pdf> [out.cpp]
import re, subprocess, sys
from math import prod

pdf = sys.argv[1]
out_path = sys.argv[2] if len(sys.argv) > 2 else 'src/media/Vp9Data.cpp'
text = subprocess.run(['pdftotext', '-layout', pdf, '-'], check=True, capture_output=True, text=True).stdout
lines = [l for l in text.splitlines()
         if 'Copyright ©' not in l and 'VP9 Bitstream & Decoding Process Specification' not in l]
text = '\n'.join(lines)

symbols = {}
for i, name in enumerate(['BLOCK_4X4', 'BLOCK_4X8', 'BLOCK_8X4', 'BLOCK_8X8', 'BLOCK_8X16', 'BLOCK_16X8', 'BLOCK_16X16',
                          'BLOCK_16X32', 'BLOCK_32X16', 'BLOCK_32X32', 'BLOCK_32X64', 'BLOCK_64X32', 'BLOCK_64X64']):
    symbols[name] = i
symbols['BLOCK_INVALID'] = 14
for i, name in enumerate(['TX_4X4', 'TX_8X8', 'TX_16X16', 'TX_32X32']):
    symbols[name] = i
for i, name in enumerate(['DCT_DCT', 'ADST_DCT', 'DCT_ADST', 'ADST_ADST']):
    symbols[name] = i
for i, name in enumerate(['EIGHTTAP', 'EIGHTTAP_SMOOTH', 'EIGHTTAP_SHARP', 'BILINEAR']):
    symbols[name] = i
for name, value in [('BOTH_ZERO', 0), ('ZERO_PLUS_PREDICTED', 1), ('BOTH_PREDICTED', 2), ('NEW_PLUS_NON_INTRA', 3),
                    ('BOTH_NEW', 4), ('INTRA_PLUS_NON_INTRA', 5), ('BOTH_INTRA', 6), ('INVALID_CASE', 9)]:
    symbols[name] = value

# name: (C type, dimensions). Ragged rows (cat_probs) are padded with zeros.
tables = {
    'inv_map_table': ('std::uint8_t', [255]),
    'extra_bits': ('std::uint8_t', [11, 3]),
    'cat_probs': ('std::uint8_t', [7, 14]),
    'mv_ref_blocks': ('std::int8_t', [13, 8, 2]),
    'mode_2_counter': ('std::uint8_t', [14]),
    'counter_to_context': ('std::uint8_t', [19]),
    'idx_n_column_to_subblock': ('std::uint8_t', [4, 2]),
    'subpel_filters': ('std::int16_t', [4, 16, 8]),
    'dc_qlookup': ('std::int16_t', [3, 256]),
    'ac_qlookup': ('std::int16_t', [3, 256]),
    'cos64_lookup': ('std::int16_t', [33]),
    'max_txsize_lookup': ('std::uint8_t', [13]),
    'ss_size_lookup': ('std::uint8_t', [13, 2, 2]),
    'default_scan_4x4': ('std::int16_t', [16]),
    'col_scan_4x4': ('std::int16_t', [16]),
    'row_scan_4x4': ('std::int16_t', [16]),
    'default_scan_8x8': ('std::int16_t', [64]),
    'col_scan_8x8': ('std::int16_t', [64]),
    'row_scan_8x8': ('std::int16_t', [64]),
    'default_scan_16x16': ('std::int16_t', [256]),
    'col_scan_16x16': ('std::int16_t', [256]),
    'row_scan_16x16': ('std::int16_t', [256]),
    'default_scan_32x32': ('std::int16_t', [1024]),
    'b_width_log2_lookup': ('std::uint8_t', [13]),
    'b_height_log2_lookup': ('std::uint8_t', [13]),
    'num_4x4_blocks_wide_lookup': ('std::uint8_t', [13]),
    'num_4x4_blocks_high_lookup': ('std::uint8_t', [13]),
    'mi_width_log2_lookup': ('std::uint8_t', [13]),
    'num_8x8_blocks_wide_lookup': ('std::uint8_t', [13]),
    'mi_height_log2_lookup': ('std::uint8_t', [13]),
    'num_8x8_blocks_high_lookup': ('std::uint8_t', [13]),
    'size_group_lookup': ('std::uint8_t', [13]),
    'tx_mode_to_biggest_tx_size': ('std::uint8_t', [5]),
    'subsize_lookup': ('std::uint8_t', [4, 13]),
    'coefband_4x4': ('std::uint8_t', [16]),
    'coefband_8x8plus': ('std::uint8_t', [1024]),
    'energy_class': ('std::uint8_t', [12]),
    'mode2txfm_map': ('std::uint8_t', [14]),
    'pareto_table': ('std::uint8_t', [128, 8]),
    'kf_partition_probs': ('std::uint8_t', [16, 3]),
    'kf_y_mode_probs': ('std::uint8_t', [10, 10, 9]),
    'kf_uv_mode_probs': ('std::uint8_t', [10, 9]),
    'default_partition_probs': ('std::uint8_t', [16, 3]),
    'default_y_mode_probs': ('std::uint8_t', [4, 9]),
    'default_uv_mode_probs': ('std::uint8_t', [10, 9]),
    'default_skip_prob': ('std::uint8_t', [3]),
    'default_is_inter_prob': ('std::uint8_t', [4]),
    'default_comp_mode_prob': ('std::uint8_t', [5]),
    'default_comp_ref_prob': ('std::uint8_t', [5]),
    'default_single_ref_prob': ('std::uint8_t', [5, 2]),
    'default_mv_sign_prob': ('std::uint8_t', [2]),
    'default_mv_bits_prob': ('std::uint8_t', [2, 10]),
    'default_mv_class0_bit_prob': ('std::uint8_t', [2]),
    'default_tx_probs': ('std::uint8_t', [4, 2, 3]),
    'default_inter_mode_probs': ('std::uint8_t', [7, 3]),
    'default_interp_filter_probs': ('std::uint8_t', [4, 2]),
    'default_mv_joint_probs': ('std::uint8_t', [3]),
    'default_mv_class_probs': ('std::uint8_t', [2, 10]),
    'default_mv_class0_fr_probs': ('std::uint8_t', [2, 2, 3]),
    'default_mv_class0_hp_prob': ('std::uint8_t', [2]),
    'default_mv_fr_probs': ('std::uint8_t', [2, 3]),
    'default_mv_hp_prob': ('std::uint8_t', [2]),
    'default_coef_probs': ('std::uint8_t', [4, 2, 2, 6, 6, 3]),
}
ragged = {'cat_probs'}


def body_of(name):
    # The definition: the name, its dimensions, '=', then the braces.
    m = re.search(r'(?m)^\s*' + re.escape(name) + r'\s*\[[^=]*?=\s*\{', text)
    if not m:
        sys.exit(f'{name}: not found')
    at = m.end() - 1
    depth = 0
    for k in range(at, len(text)):
        if text[k] == '{':
            depth += 1
        elif text[k] == '}':
            depth -= 1
            if depth == 0:
                return text[at:k + 1]
    sys.exit(f'{name}: unbalanced braces')


def strip_comments(s):
    s = re.sub(r'/\*.*?\*/', ' ', s, flags=re.S)
    return re.sub(r'//[^\n]*', ' ', s)


def parse(body):
    # A nested list of the values, by brace.
    tokens = re.findall(r'\{|\}|-?\d+|[A-Za-z_][A-Za-z_0-9]*', strip_comments(body))
    stack = [[]]
    for t in tokens:
        if t == '{':
            stack.append([])
        elif t == '}':
            done = stack.pop()
            stack[-1].append(done)
        elif re.fullmatch(r'-?\d+', t):
            stack[-1].append(int(t))
        elif t in symbols:
            stack[-1].append(symbols[t])
        else:
            sys.exit(f'unknown symbol {t}')
    return stack[0][0]


def flatten(v):
    if isinstance(v, int):
        return [v]
    return [x for item in v for x in flatten(item)]


def c_array(name, ctype, dims, values):
    def nest(vals, dims, indent):
        if len(dims) == 1:
            rows = [vals[i:i + 16] for i in range(0, len(vals), 16)]
            inner = (',\n' + '    ' * (indent + 1)).join(', '.join(str(x) for x in r) for r in rows)
            return '{ ' + inner + ' }' if len(rows) == 1 else '{\n' + '    ' * (indent + 1) + inner + ',\n' + '    ' * indent + '}'
        step = prod(dims[1:])
        parts = [nest(vals[i * step:(i + 1) * step], dims[1:], indent + 1) for i in range(dims[0])]
        return '{\n' + ''.join('    ' * (indent + 1) + p + ',\n' for p in parts) + '    ' * indent + '}'
    return f'{ctype} const {name}' + ''.join(f'[{d}]' for d in dims) + ' = ' + nest(values, dims, 0) + ';\n'


out = ['// Generated by tools/gen-vp9-tables.py from the VP9 Bitstream & Decoding Process', '// Specification (v0.7, 2017-02-22); do not edit.',
       '#include "media/Vp9Data.h"', '', 'namespace sashfold::media::vp9data {', '']
for name, (ctype, dims) in tables.items():
    tree = parse(body_of(name))
    if name in ragged:
        rows = [flatten(r) for r in tree]
        values = [x for r in rows for x in (r + [0] * (dims[1] - len(r)))]
    else:
        values = flatten(tree)
    if len(values) != prod(dims):
        sys.exit(f'{name}: {len(values)} values, {prod(dims)} declared')
    out.append(c_array(name, ctype, dims, values))
out.append('}')
open(out_path, 'w').write('\n'.join(out) + '\n')
print(f'wrote {out_path}: {len(tables)} tables')
