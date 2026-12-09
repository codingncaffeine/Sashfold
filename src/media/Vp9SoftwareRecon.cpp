#include "media/Vp9Data.h"
#include "media/Vp9SoftwareInternal.h"
#include "media/Vp9Transforms.h"

#include <algorithm>
#include <cstring>
#include <mutex>

// Prediction (section 8.5) and reconstruction (8.6, 8.7), for samples of
// one byte (8 bits) or two (10 and 12).

namespace sashfold::media::vp9 {

using namespace vp9data;

std::uint8_t pareto_full[256][8];

namespace {

struct ScanTables {
    ScanOrder orders[4][4];
    std::int16_t neighbors[4][4][1024][2];
};
ScanTables g_scans;

void build_neighbors(int tx_size, int tx_type, std::int16_t const* scan, std::int16_t (*out)[2])
{
    int const n = 4 << tx_size;
    int const count = n * n;
    out[0][0] = out[0][1] = 0;
    for (int c = 1; c < count; ++c) {
        int const pos = scan[c];
        int const i = pos / n;
        int const j = pos % n;
        int a, b;
        if (i > 0 && j > 0) {
            int const above = (i - 1) * n + j;
            int const left = i * n + j - 1;
            if (tx_type == DCT_ADST)
                a = b = above;
            else if (tx_type == ADST_DCT)
                a = b = left;
            else
                a = above, b = left;
        } else if (i > 0) {
            a = b = (i - 1) * n + j;
        } else {
            a = b = i * n + j - 1;
        }
        out[c][0] = static_cast<std::int16_t>(a);
        out[c][1] = static_cast<std::int16_t>(b);
    }
}

}

void init_tables()
{
    static std::once_flag once;
    std::call_once(once, [] {
        for (int p = 1; p < 256; ++p) {
            int const x = (p - 1) / 2;
            for (int node = 0; node < 8; ++node) {
                if (p & 1)
                    pareto_full[p][node] = pareto_table[x][node];
                else
                    pareto_full[p][node] = static_cast<std::uint8_t>((pareto_table[x][node] + pareto_table[x + 1][node]) >> 1);
            }
        }
        std::int16_t const* scans[4][3] = {
            { default_scan_4x4, row_scan_4x4, col_scan_4x4 },
            { default_scan_8x8, row_scan_8x8, col_scan_8x8 },
            { default_scan_16x16, row_scan_16x16, col_scan_16x16 },
            { default_scan_32x32, default_scan_32x32, default_scan_32x32 },
        };
        for (int tx = 0; tx < 4; ++tx) {
            for (int type = 0; type < 4; ++type) {
                // ADST_DCT reads by rows, DCT_ADST by columns (section 6.4.25);
                // 32x32 is DCT_DCT whatever the mode.
                int const which = tx == TX_32X32 ? 0 : (type == ADST_DCT ? 1 : (type == DCT_ADST ? 2 : 0));
                int const nb_type = tx == TX_32X32 ? DCT_DCT : type;
                std::int16_t const* scan = scans[tx][which];
                build_neighbors(tx, nb_type, scan, g_scans.neighbors[tx][type]);
                g_scans.orders[tx][type] = { scan, g_scans.neighbors[tx][type] };
            }
        }
    });
}

ScanOrder const& scan_order(int tx_size, int tx_type)
{
    return g_scans.orders[tx_size][tx_type];
}

namespace {

inline int round2(int x, int n) { return (x + (1 << (n - 1))) >> n; }

template<typename Pixel>
inline Pixel clip_pixel(int value, int max)
{
    return static_cast<Pixel>(std::clamp(value, 0, max));
}

// Intra prediction (section 8.5.1).
template<typename Pixel>
void intra(FrameState const& f, int plane, int x, int y, bool have_left, bool have_above, bool not_on_right, int tx_size, int mode)
{
    Picture& pic = *f.picture;
    int const stride = pic.planes[static_cast<std::size_t>(plane)].stride;
    Pixel* const buf = pic.plane<Pixel>(plane);
    int const bit_depth = pic.bit_depth;
    int const max_value = (1 << bit_depth) - 1;
    int const base = 1 << (bit_depth - 1);
    int const log2_size = tx_size + 2;
    int const size = 1 << log2_size;
    int const sub_x = plane > 0 ? pic.subsampling_x : 0;
    int const sub_y = plane > 0 ? pic.subsampling_y : 0;
    int const max_x = ((f.mi_cols * 8) >> sub_x) - 1;
    int const max_y = ((f.mi_rows * 8) >> sub_y) - 1;

    int above_storage[65];
    int* const above = above_storage + 1;
    int left[32] = {}; // every case below fills it; GCC on AArch64 cannot tell
    if (!have_above) {
        for (int i = 0; i < 2 * size; ++i)
            above[i] = base - 1;
    } else {
        Pixel const* row = buf + static_cast<std::ptrdiff_t>(y - 1) * stride;
        for (int i = 0; i < size; ++i)
            above[i] = row[std::min(max_x, x + i)];
        if (not_on_right && tx_size == TX_4X4) {
            for (int i = size; i < 2 * size; ++i)
                above[i] = row[std::min(max_x, x + i)];
        } else {
            for (int i = size; i < 2 * size; ++i)
                above[i] = above[size - 1];
        }
    }
    if (have_above && have_left)
        above[-1] = buf[static_cast<std::ptrdiff_t>(y - 1) * stride + std::min(max_x, x - 1)];
    else if (have_above)
        above[-1] = base + 1;
    else
        above[-1] = base - 1;
    if (have_left) {
        for (int i = 0; i < size; ++i)
            left[i] = buf[static_cast<std::ptrdiff_t>(std::min(max_y, y + i)) * stride + x - 1];
    } else {
        for (int i = 0; i < size; ++i)
            left[i] = base + 1;
    }

    Pixel* const out = buf + static_cast<std::ptrdiff_t>(y) * stride + x;
    auto at = [out, stride](int i, int j) -> Pixel& { return out[static_cast<std::ptrdiff_t>(i) * stride + j]; };
    switch (mode) {
    case V_PRED:
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j)
                at(i, j) = static_cast<Pixel>(above[j]);
        }
        break;
    case H_PRED:
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j)
                at(i, j) = static_cast<Pixel>(left[i]);
        }
        break;
    case D207_PRED: {
        int pred[32][32];
        for (int j = 0; j < size; ++j)
            pred[size - 1][j] = left[size - 1];
        for (int i = 0; i < size - 1; ++i)
            pred[i][0] = round2(left[i] + left[i + 1], 1);
        for (int i = 0; i < size - 2; ++i)
            pred[i][1] = round2(left[i] + 2 * left[i + 1] + left[i + 2], 2);
        pred[size - 2][1] = round2(left[size - 2] + 3 * left[size - 1], 2);
        for (int j = 2; j < size; ++j) {
            for (int i = size - 2; i >= 0; --i)
                pred[i][j] = pred[i + 1][j - 2];
        }
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j)
                at(i, j) = static_cast<Pixel>(pred[i][j]);
        }
        break;
    }
    case D45_PRED:
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j) {
                at(i, j) = static_cast<Pixel>(i + j + 2 < size * 2 ? round2(above[i + j] + above[i + j + 1] * 2 + above[i + j + 2], 2)
                                                                  : above[2 * size - 1]);
            }
        }
        break;
    case D63_PRED:
        for (int i = 0; i < size; ++i) {
            int const i2 = i / 2;
            for (int j = 0; j < size; ++j) {
                at(i, j) = static_cast<Pixel>((i & 1) ? round2(above[i2 + j] + above[i2 + j + 1] * 2 + above[i2 + j + 2], 2)
                                                      : round2(above[i2 + j] + above[i2 + j + 1], 1));
            }
        }
        break;
    case D117_PRED: {
        int pred[32][32];
        for (int j = 0; j < size; ++j)
            pred[0][j] = round2(above[j - 1] + above[j], 1);
        pred[1][0] = round2(left[0] + 2 * above[-1] + above[0], 2);
        for (int j = 1; j < size; ++j)
            pred[1][j] = round2(above[j - 2] + 2 * above[j - 1] + above[j], 2);
        pred[2][0] = round2(above[-1] + 2 * left[0] + left[1], 2);
        for (int i = 3; i < size; ++i)
            pred[i][0] = round2(left[i - 3] + 2 * left[i - 2] + left[i - 1], 2);
        for (int i = 2; i < size; ++i) {
            for (int j = 1; j < size; ++j)
                pred[i][j] = pred[i - 2][j - 1];
        }
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j)
                at(i, j) = static_cast<Pixel>(pred[i][j]);
        }
        break;
    }
    case D135_PRED: {
        int pred[32][32];
        pred[0][0] = round2(left[0] + 2 * above[-1] + above[0], 2);
        for (int j = 1; j < size; ++j)
            pred[0][j] = round2(above[j - 2] + 2 * above[j - 1] + above[j], 2);
        pred[1][0] = round2(above[-1] + 2 * left[0] + left[1], 2);
        for (int i = 2; i < size; ++i)
            pred[i][0] = round2(left[i - 2] + 2 * left[i - 1] + left[i], 2);
        for (int i = 1; i < size; ++i) {
            for (int j = 1; j < size; ++j)
                pred[i][j] = pred[i - 1][j - 1];
        }
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j)
                at(i, j) = static_cast<Pixel>(pred[i][j]);
        }
        break;
    }
    case D153_PRED: {
        int pred[32][32];
        pred[0][0] = round2(left[0] + above[-1], 1);
        for (int i = 1; i < size; ++i)
            pred[i][0] = round2(left[i - 1] + left[i], 1);
        pred[0][1] = round2(left[0] + 2 * above[-1] + above[0], 2);
        pred[1][1] = round2(above[-1] + 2 * left[0] + left[1], 2);
        for (int i = 2; i < size; ++i)
            pred[i][1] = round2(left[i - 2] + 2 * left[i - 1] + left[i], 2);
        for (int j = 2; j < size; ++j)
            pred[0][j] = round2(above[j - 3] + 2 * above[j - 2] + above[j - 1], 2);
        for (int i = 1; i < size; ++i) {
            for (int j = 2; j < size; ++j)
                pred[i][j] = pred[i - 1][j - 2];
        }
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j)
                at(i, j) = static_cast<Pixel>(pred[i][j]);
        }
        break;
    }
    case TM_PRED:
        for (int i = 0; i < size; ++i) {
            for (int j = 0; j < size; ++j)
                at(i, j) = clip_pixel<Pixel>(above[j] + left[i] - above[-1], max_value);
        }
        break;
    default: { // DC_PRED
        int value;
        if (have_left && have_above) {
            int sum = 0;
            for (int k = 0; k < size; ++k)
                sum += left[k] + above[k];
            value = (sum + size) >> (log2_size + 1);
        } else if (have_left) {
            int sum = 0;
            for (int k = 0; k < size; ++k)
                sum += left[k];
            value = (sum + (1 << (log2_size - 1))) >> log2_size;
        } else if (have_above) {
            int sum = 0;
            for (int k = 0; k < size; ++k)
                sum += above[k];
            value = (sum + (1 << (log2_size - 1))) >> log2_size;
        } else {
            value = base;
        }
        for (int i = 0; i < size; ++i) {
            Pixel* row = &at(i, 0);
            std::fill(row, row + size, static_cast<Pixel>(value));
        }
        break;
    }
    }
}

// One row of the 8-tap filter: out[c] = Clip1(Round2(sum of taps[t] *
// in[c + t * step], 7)) for W samples, the width known to the compiler so
// it lays the samples side by side.
template<int W, typename Sample>
inline void filter_row_w(Sample const* __restrict in, std::ptrdiff_t step, std::uint16_t* __restrict out, std::int16_t const* taps, int max_value)
{
    int sum[W];
    for (int c = 0; c < W; ++c)
        sum[c] = 64 + taps[0] * in[c];
    for (int t = 1; t < 8; ++t) {
        int const tap = taps[t];
        Sample const* row = in + t * step;
        for (int c = 0; c < W; ++c)
            sum[c] += tap * row[c];
    }
    for (int c = 0; c < W; ++c) {
        int const v = sum[c] >> 7;
        out[c] = static_cast<std::uint16_t>(v < 0 ? 0 : (v > max_value ? max_value : v));
    }
}

template<typename Sample>
inline void filter_row(Sample const* in, std::ptrdiff_t step, std::uint16_t* out, int w, std::int16_t const* taps, int max_value)
{
    switch (w) {
    case 4: filter_row_w<4>(in, step, out, taps, max_value); break;
    case 8: filter_row_w<8>(in, step, out, taps, max_value); break;
    case 16: filter_row_w<16>(in, step, out, taps, max_value); break;
    case 32: filter_row_w<32>(in, step, out, taps, max_value); break;
    default:
        for (int c = 0; c < w; c += 64)
            filter_row_w<64>(in + c, step, out + c, taps, max_value);
        break;
    }
}

// The block inter prediction process (section 8.5.2.4) for one reference:
// `pred` gets w x h samples, `pred_stride` apart.
template<typename Pixel>
void predict_block(Picture const& ref, int plane, int start_x, int start_y, int x_step, int y_step, int w, int h, int filter,
    std::uint16_t* pred, int pred_stride, int max_value)
{
    int const sub_x = plane > 0 ? ref.subsampling_x : 0;
    int const sub_y = plane > 0 ? ref.subsampling_y : 0;
    int const last_x = ((ref.width + sub_x) >> sub_x) - 1;
    int const last_y = ((ref.height + sub_y) >> sub_y) - 1;
    int const stride = ref.planes[static_cast<std::size_t>(plane)].stride;
    Pixel const* const src = ref.plane<Pixel>(plane);
    auto const& filters = subpel_filters[filter];

    int const intermediate_height = (((h - 1) * y_step + 15) >> 4) + 8;
    // At most ((64 - 1) * 80 + 15) / 16 + 8 rows of 64 (a step of 80 is
    // five times smaller, the most a reference may be).
    thread_local std::uint16_t intermediate[331 * 64];
    int const x0 = (start_x >> 4) - 3;
    int const y0 = (start_y >> 4) - 3;

    if (x_step == 16 && y_step == 16) {
        int const frac_x = start_x & 15;
        int const frac_y = start_y & 15;
        // The samples read: (w + 7) x (h + 7) from (x0, y0), clamped to
        // the reference's edges where they run past them.
        thread_local Pixel block[(64 + 7) * (64 + 7)];
        Pixel const* base;
        int base_stride;
        if (x0 >= 0 && y0 >= 0 && x0 + w + 7 - 1 <= last_x && y0 + h + 7 - 1 <= last_y) {
            base = src + static_cast<std::ptrdiff_t>(y0) * stride + x0;
            base_stride = stride;
        } else {
            for (int r = 0; r < h + 7; ++r) {
                Pixel const* row = src + static_cast<std::ptrdiff_t>(std::clamp(y0 + r, 0, last_y)) * stride;
                for (int c = 0; c < w + 7; ++c)
                    block[r * (w + 7) + c] = row[std::clamp(x0 + c, 0, last_x)];
            }
            base = block;
            base_stride = w + 7;
        }
        if (frac_x == 0 && frac_y == 0) {
            for (int r = 0; r < h; ++r) {
                Pixel const* s = base + static_cast<std::ptrdiff_t>(r + 3) * base_stride + 3;
                for (int c = 0; c < w; ++c)
                    pred[r * pred_stride + c] = s[c];
            }
            return;
        }
        std::int16_t const* fx = filters[frac_x];
        std::int16_t const* fy = filters[frac_y];
        if (frac_y == 0) {
            for (int r = 0; r < h; ++r)
                filter_row(base + static_cast<std::ptrdiff_t>(r + 3) * base_stride, 1, pred + r * pred_stride, w, fx, max_value);
            return;
        }
        if (frac_x == 0) {
            for (int r = 0; r < h; ++r)
                filter_row(base + static_cast<std::ptrdiff_t>(r) * base_stride + 3, base_stride, pred + r * pred_stride, w, fy, max_value);
            return;
        }
        for (int r = 0; r < h + 7; ++r)
            filter_row(base + static_cast<std::ptrdiff_t>(r) * base_stride, 1, intermediate + r * 64, w, fx, max_value);
        for (int r = 0; r < h; ++r)
            filter_row(intermediate + r * 64, std::ptrdiff_t { 64 }, pred + r * pred_stride, w, fy, max_value);
        return;
    }

    // A scaled reference: the specification's procedure as it stands.
    for (int r = 0; r < intermediate_height; ++r) {
        Pixel const* row = src + static_cast<std::ptrdiff_t>(std::clamp((start_y >> 4) + r - 3, 0, last_y)) * stride;
        for (int c = 0; c < w; ++c) {
            int const p = start_x + x_step * c;
            std::int16_t const* fx = filters[p & 15];
            int sum = 0;
            for (int t = 0; t < 8; ++t)
                sum += fx[t] * row[std::clamp((p >> 4) + t - 3, 0, last_x)];
            intermediate[r * 64 + c] = static_cast<std::uint16_t>(std::clamp(round2(sum, 7), 0, max_value));
        }
    }
    for (int r = 0; r < h; ++r) {
        int const p = (start_y & 15) + y_step * r;
        std::int16_t const* fy = filters[p & 15];
        for (int c = 0; c < w; ++c) {
            int sum = 0;
            for (int t = 0; t < 8; ++t)
                sum += fy[t] * intermediate[((p >> 4) + t) * 64 + c];
            pred[r * pred_stride + c] = static_cast<std::uint16_t>(std::clamp(round2(sum, 7), 0, max_value));
        }
    }
}

int round_mv_comp_q2(int value) { return (value < 0 ? value - 1 : value + 1) / 2; }
int round_mv_comp_q4(int value) { return (value < 0 ? value - 2 : value + 2) / 4; }

template<typename Pixel>
void inter(FrameState const& f, ModeInfo const& block, int mi_row, int mi_col, int plane, int x, int y, int w, int h, int block_index)
{
    Picture& pic = *f.picture;
    Vp9FrameHeader const& header = *f.header;
    bool const compound = block.ref_frame[1] > INTRA_FRAME;
    int const max_value = (1 << pic.bit_depth) - 1;
    int const sx = plane > 0 ? header.subsampling_x : 0;
    int const sy = plane > 0 ? header.subsampling_y : 0;
    thread_local std::uint16_t preds[2][64 * 64];

    for (int list = 0; list < 1 + compound; ++list) {
        // Motion vector selection (8.5.2.1).
        Mv const* mvs = block.mv[list];
        int mv_row, mv_col;
        if (plane == 0 || block.size >= BLOCK_8X8 || (!header.subsampling_x && !header.subsampling_y)) {
            mv_row = mvs[block_index].row;
            mv_col = mvs[block_index].col;
        } else if (!header.subsampling_x && header.subsampling_y) {
            mv_row = round_mv_comp_q2(mvs[block_index].row + mvs[block_index + 2].row);
            mv_col = round_mv_comp_q2(mvs[block_index].col + mvs[block_index + 2].col);
        } else if (header.subsampling_x && !header.subsampling_y) {
            mv_row = round_mv_comp_q2(mvs[block_index].row + mvs[block_index + 1].row);
            mv_col = round_mv_comp_q2(mvs[block_index].col + mvs[block_index + 1].col);
        } else {
            mv_row = round_mv_comp_q4(mvs[0].row + mvs[1].row + mvs[2].row + mvs[3].row);
            mv_col = round_mv_comp_q4(mvs[0].col + mvs[1].col + mvs[2].col + mvs[3].col);
        }
        // Clamping (8.5.2.2).
        int const bh = num_8x8_blocks_high_lookup[block.size];
        int const bw = num_8x8_blocks_wide_lookup[block.size];
        int const to_top = -((mi_row * 8) * 16) >> sy;
        int const to_bottom = (((f.mi_rows - bh - mi_row) * 8) * 16) >> sy;
        int const to_left = -((mi_col * 8) * 16) >> sx;
        int const to_right = (((f.mi_cols - bw - mi_col) * 8) * 16) >> sx;
        int const spel_left = (4 + ((bw * 8) >> sx)) << 4;
        int const spel_right = spel_left - 16;
        int const spel_top = (4 + ((bh * 8) >> sy)) << 4;
        int const spel_bottom = spel_top - 16;
        int const clamped_row = std::clamp((2 * mv_row) >> sy, to_top - spel_top, to_bottom + spel_bottom);
        int const clamped_col = std::clamp((2 * mv_col) >> sx, to_left - spel_left, to_right + spel_right);
        // Scaling (8.5.2.3).
        Reference const& ref = f.references[static_cast<std::size_t>(block.ref_frame[list] - LAST_FRAME)];
        if (!ref.picture || !ref.valid)
            return;
        int start_x, start_y;
        if (!ref.scaled()) {
            start_x = (x << 4) + clamped_col;
            start_y = (y << 4) + clamped_row;
        } else {
            std::int64_t const base_x = (static_cast<std::int64_t>(x) * ref.x_scale) >> 14;
            std::int64_t const base_y = (static_cast<std::int64_t>(y) * ref.y_scale) >> 14;
            std::int64_t const luma_x = plane > 0 ? static_cast<std::int64_t>(x) << header.subsampling_x : x;
            std::int64_t const luma_y = plane > 0 ? static_cast<std::int64_t>(y) << header.subsampling_y : y;
            std::int64_t const frac_x = ((16 * luma_x * ref.x_scale) >> 14) & 15;
            std::int64_t const frac_y = ((16 * luma_y * ref.y_scale) >> 14) & 15;
            std::int64_t const d_x = ((static_cast<std::int64_t>(clamped_col) * ref.x_scale) >> 14) + frac_x;
            std::int64_t const d_y = ((static_cast<std::int64_t>(clamped_row) * ref.y_scale) >> 14) + frac_y;
            start_x = static_cast<int>((base_x << 4) + d_x);
            start_y = static_cast<int>((base_y << 4) + d_y);
        }
        predict_block<Pixel>(*ref.picture, plane, start_x, start_y, ref.x_step, ref.y_step, w, h, block.interp_filter, preds[list], 64,
            max_value);
    }
    int const stride = pic.planes[static_cast<std::size_t>(plane)].stride;
    Pixel* out = pic.plane<Pixel>(plane) + static_cast<std::ptrdiff_t>(y) * stride + x;
    if (!compound) {
        for (int r = 0; r < h; ++r) {
            for (int c = 0; c < w; ++c)
                out[static_cast<std::ptrdiff_t>(r) * stride + c] = static_cast<Pixel>(preds[0][r * 64 + c]);
        }
    } else {
        for (int r = 0; r < h; ++r) {
            for (int c = 0; c < w; ++c)
                out[static_cast<std::ptrdiff_t>(r) * stride + c] = static_cast<Pixel>((preds[0][r * 64 + c] + preds[1][r * 64 + c] + 1) >> 1);
        }
    }
}

using Transform = void (*)(std::int32_t const*, std::int32_t*);

Transform dct_of(int n)
{
    switch (n) {
    case 2: return inverse_dct4;
    case 3: return inverse_dct8;
    case 4: return inverse_dct16;
    default: return inverse_dct32;
    }
}

Transform adst_of(int n)
{
    switch (n) {
    case 2: return inverse_adst4;
    case 3: return inverse_adst8;
    default: return inverse_adst16;
    }
}

void inverse_wht(std::int32_t* t, int shift)
{
    int a = t[0] >> shift;
    int c = t[1] >> shift;
    int d = t[2] >> shift;
    int b = t[3] >> shift;
    a += c;
    d -= b;
    int const e = (a - d) >> 1;
    b = e - b;
    c = e - c;
    a -= b;
    d += c;
    t[0] = a;
    t[1] = b;
    t[2] = c;
    t[3] = d;
}

template<typename Pixel>
void add_residual(FrameState const& f, int plane, int x, int y, int tx_size, int tx_type, bool lossless, std::int32_t* coefs, int eob)
{
    Picture& pic = *f.picture;
    int const stride = pic.planes[static_cast<std::size_t>(plane)].stride;
    Pixel* const out = pic.plane<Pixel>(plane) + static_cast<std::ptrdiff_t>(y) * stride + x;
    int const max_value = (1 << pic.bit_depth) - 1;
    int const n = tx_size + 2;
    int const n0 = 1 << n;
    ScanOrder const& order = scan_order(tx_size, tx_type);

    if (lossless) {
        alignas(16) std::int32_t block[16];
        std::memcpy(block, coefs, sizeof block);
        for (int i = 0; i < 4; ++i)
            inverse_wht(block + 4 * i, 2);
        for (int j = 0; j < 4; ++j) {
            std::int32_t column[4] { block[j], block[4 + j], block[8 + j], block[12 + j] };
            inverse_wht(column, 0);
            for (int i = 0; i < 4; ++i) {
                Pixel& sample = out[static_cast<std::ptrdiff_t>(i) * stride + j];
                sample = clip_pixel<Pixel>(sample + column[i], max_value);
            }
        }
        for (int i = 0; i < eob; ++i)
            coefs[order.scan[i]] = 0;
        return;
    }

    int const shift = std::min(6, n + 2);
    if (eob == 1 && tx_type == DCT_DCT) {
        // Only the DC: every output of each pass is the same value.
        auto const r14 = [](std::int64_t v) { return static_cast<std::int32_t>((v + (1 << 13)) >> 14); };
        std::int32_t const row = r14(static_cast<std::int64_t>(coefs[0]) * 11585);
        std::int32_t const value = r14(static_cast<std::int64_t>(row) * 11585);
        int const residual = static_cast<int>((static_cast<std::int64_t>(value) + (1 << (shift - 1))) >> shift);
        for (int i = 0; i < n0; ++i) {
            Pixel* line = out + static_cast<std::ptrdiff_t>(i) * stride;
            for (int j = 0; j < n0; ++j)
                line[j] = clip_pixel<Pixel>(line[j] + residual, max_value);
        }
        coefs[0] = 0;
        return;
    }

    // The rows holding a coefficient: the rest transform to zero.
    int last_row = 0;
    for (int i = 0; i < eob; ++i)
        last_row = std::max(last_row, order.scan[i] >> n);

    alignas(32) std::int32_t block[32 * 32];
    Transform const row_transform = (tx_type == DCT_DCT || tx_type == ADST_DCT) ? dct_of(n) : adst_of(n);
    Transform const column_transform = (tx_type == DCT_DCT || tx_type == DCT_ADST) ? dct_of(n) : adst_of(n);
    for (int i = 0; i <= last_row; ++i)
        row_transform(coefs + i * n0, block + i * n0);
    std::memset(block + (last_row + 1) * n0, 0, sizeof(std::int32_t) * static_cast<std::size_t>((n0 - last_row - 1) * n0));
    std::int32_t column[32];
    for (int j = 0; j < n0; ++j) {
        for (int i = 0; i < n0; ++i)
            column[i] = block[i * n0 + j];
        column_transform(column, column);
        for (int i = 0; i < n0; ++i) {
            Pixel& sample = out[static_cast<std::ptrdiff_t>(i) * stride + j];
            int const residual = static_cast<int>((static_cast<std::int64_t>(column[i]) + (1 << (shift - 1))) >> shift);
            sample = clip_pixel<Pixel>(sample + residual, max_value);
        }
    }
    for (int i = 0; i < eob; ++i)
        coefs[order.scan[i]] = 0;
}

}

void predict_intra(FrameState const& f, int plane, int x, int y, bool have_left, bool have_above, bool not_on_right, int tx_size, int mode)
{
    if (f.high_bit_depth)
        intra<std::uint16_t>(f, plane, x, y, have_left, have_above, not_on_right, tx_size, mode);
    else
        intra<std::uint8_t>(f, plane, x, y, have_left, have_above, not_on_right, tx_size, mode);
}

void predict_inter(FrameState const& f, ModeInfo const& block, int mi_row, int mi_col, int plane, int x, int y, int w, int h, int block_index)
{
    if (f.high_bit_depth)
        inter<std::uint16_t>(f, block, mi_row, mi_col, plane, x, y, w, h, block_index);
    else
        inter<std::uint8_t>(f, block, mi_row, mi_col, plane, x, y, w, h, block_index);
}

void reconstruct(FrameState const& f, int plane, int x, int y, int tx_size, int tx_type, bool lossless, std::int32_t* coefs, int eob)
{
    if (f.high_bit_depth)
        add_residual<std::uint16_t>(f, plane, x, y, tx_size, tx_type, lossless, coefs, eob);
    else
        add_residual<std::uint8_t>(f, plane, x, y, tx_size, tx_type, lossless, coefs, eob);
}

}
