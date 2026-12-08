#include "media/Vp9Data.h"
#include "media/Vp9SoftwareInternal.h"

#include <algorithm>
#include <cstdlib>

// The loop filter (section 8.8): superblock by superblock in raster order,
// each plane's vertical edges and then its horizontal ones. The decisions
// the specification makes for each sample of an edge are the same for
// runs of four, so they are made once a run.

namespace sashfold::media::vp9 {

using namespace vp9data;

namespace {

struct Strength {
    int limit;
    int blimit;
    int thresh;
};

// One position across an edge: `p` points at q0, `step` apart.
template<typename Pixel>
void filter_sample(Pixel* p, std::ptrdiff_t step, Strength const& s, int filter_size, int bit_depth)
{
    auto at = [p, step](int k) -> int { return p[k * step]; };
    int const shift = bit_depth - 8;
    int const q0 = at(0), q1 = at(1), q2 = at(2), q3 = at(3);
    int const p0 = at(-1), p1 = at(-2), p2 = at(-3), p3 = at(-4);
    int const thresh = s.thresh << shift;
    bool const hev = std::abs(p1 - p0) > thresh || std::abs(q1 - q0) > thresh;
    int const limit = s.limit << shift;
    int const blimit = s.blimit << shift;
    bool const mask = std::abs(p3 - p2) > limit || std::abs(p2 - p1) > limit || std::abs(p1 - p0) > limit || std::abs(q1 - q0) > limit
        || std::abs(q2 - q1) > limit || std::abs(q3 - q2) > limit || std::abs(p0 - q0) * 2 + std::abs(p1 - q1) / 2 > blimit;
    if (mask)
        return;
    int const flat_threshold = 1 << shift;
    bool flat = false;
    if (filter_size >= TX_8X8) {
        flat = !(std::abs(p1 - p0) > flat_threshold || std::abs(q1 - q0) > flat_threshold || std::abs(p2 - p0) > flat_threshold
            || std::abs(q2 - q0) > flat_threshold || std::abs(p3 - p0) > flat_threshold || std::abs(q3 - q0) > flat_threshold);
    }
    if (filter_size == TX_4X4 || !flat) {
        // The narrow filter (8.8.5.2).
        int const low = -(1 << (bit_depth - 1));
        int const high = (1 << (bit_depth - 1)) - 1;
        auto clamp4 = [low, high](int v) { return std::clamp(v, low, high); };
        int const offset = 0x80 << shift;
        int const ps1 = p1 - offset, ps0 = p0 - offset, qs0 = q0 - offset, qs1 = q1 - offset;
        int filter = hev ? clamp4(ps1 - qs1) : 0;
        filter = clamp4(filter + 3 * (qs0 - ps0));
        int const filter1 = clamp4(filter + 4) >> 3;
        int const filter2 = clamp4(filter + 3) >> 3;
        p[0] = static_cast<Pixel>(clamp4(qs0 - filter1) + offset);
        p[-step] = static_cast<Pixel>(clamp4(ps0 + filter2) + offset);
        if (!hev) {
            int const f = (filter1 + 1) >> 1;
            p[step] = static_cast<Pixel>(clamp4(qs1 - f) + offset);
            p[-2 * step] = static_cast<Pixel>(clamp4(ps1 + f) + offset);
        }
        return;
    }
    bool flat2 = false;
    if (filter_size >= TX_16X16) {
        flat2 = !(std::abs(at(-8) - p0) > flat_threshold || std::abs(at(7) - q0) > flat_threshold || std::abs(at(-7) - p0) > flat_threshold
            || std::abs(at(6) - q0) > flat_threshold || std::abs(at(-6) - p0) > flat_threshold || std::abs(at(5) - q0) > flat_threshold
            || std::abs(at(-5) - p0) > flat_threshold || std::abs(at(4) - q0) > flat_threshold);
    }
    // The wide filter (8.8.5.3).
    int const log2_size = (filter_size == TX_8X8 || !flat2) ? 3 : 4;
    int const n = (1 << (log2_size - 1)) - 1;
    int samples[16];
    for (int k = -(n + 1); k <= n; ++k)
        samples[k + 8] = at(k);
    int out[16];
    for (int i = -n; i < n; ++i) {
        int t = samples[i + 8];
        for (int j = -n; j <= n; ++j)
            t += samples[std::clamp(i + j, -(n + 1), n) + 8];
        out[i + 8] = (t + (1 << (log2_size - 1))) >> log2_size;
    }
    for (int i = -n; i < n; ++i)
        p[i * step] = static_cast<Pixel>(out[i + 8]);
}

template<typename Pixel>
void superblock(FrameState const& f, int plane, int pass, int row, int col)
{
    Picture& pic = *f.picture;
    Vp9FrameHeader const& h = *f.header;
    int const sub_x = plane > 0 ? pic.subsampling_x : 0;
    int const sub_y = plane > 0 ? pic.subsampling_y : 0;
    int const sub = pass == 0 ? sub_x : sub_y;
    int const edge_len = pass == 0 ? 64 >> sub_y : 64 >> sub_x;
    int const stride = pic.planes[static_cast<std::size_t>(plane)].stride;
    Pixel* const buf = pic.plane<Pixel>(plane);
    std::ptrdiff_t const step = pass == 0 ? 1 : stride;
    int const sharpness = h.loop_filter.sharpness;
    int const sharp_shift = sharpness > 4 ? 2 : (sharpness > 0 ? 1 : 0);

    for (int edge = 0; edge < (16 >> sub); ++edge) {
        for (int i = 0; i < edge_len; i += 4) {
            int x, y;
            if (pass == 0) {
                x = col * 8 + edge * (4 << sub_x);
                y = row * 8 + (i << sub_y);
            } else {
                x = col * 8 + (i << sub_x);
                y = row * 8 + edge * (4 << sub_y);
            }
            if (x >= 8 * f.mi_cols || y >= 8 * f.mi_rows)
                break;
            if ((pass == 0 && x == 0) || (pass == 1 && y == 0))
                break;
            int const loop_col = ((x >> 3) >> sub_x) << sub_x;
            int const loop_row = ((y >> 3) >> sub_y) << sub_y;
            ModeInfo const& mi = f.mode_at(loop_row, loop_col);
            int const mi_size = mi.size;
            int tx_size = mi.tx_size;
            if (plane > 0)
                tx_size = mi_size < BLOCK_8X8 ? TX_4X4 : std::min<int>(tx_size, max_txsize_lookup[ss_size_lookup[mi_size][pic.subsampling_x][pic.subsampling_y]]);
            int const sb_size = sub == 0 ? mi_size : std::max<int>(BLOCK_16X16, mi_size);
            bool const is_intra = mi.ref_frame[0] <= INTRA_FRAME;
            bool const is_block_edge = pass == 0 ? x % (8 * num_8x8_blocks_wide_lookup[sb_size]) == 0
                                                 : y % (8 * num_8x8_blocks_high_lookup[sb_size]) == 0;
            bool is_tx_edge;
            if (pass == 1 && sub_x == 1 && (f.mi_cols & 1) && (edge & 1) && (x + 8) >= f.mi_cols * 8)
                is_tx_edge = false;
            else
                is_tx_edge = edge % (1 << tx_size) == 0;
            bool const is_32_edge = edge % 8 == 0;
            bool const apply = is_block_edge || (is_tx_edge && (is_intra || !mi.skip));
            if (!apply)
                continue;
            int base_size = (tx_size == TX_4X4 && is_32_edge) ? TX_8X8 : std::min<int>(TX_16X16, tx_size);
            int filter_size = base_size;
            if (pass == 0 && sub_x == 1 && base_size == TX_16X16 && (x >> 3) == f.mi_cols - 1)
                filter_size = TX_8X8;
            else if (pass == 1 && sub_y == 1 && base_size == TX_16X16 && (y >> 3) == f.mi_rows - 1)
                filter_size = TX_8X8;
            int const mode = mi.y_mode;
            int const mode_type = (mode == NEARESTMV || mode == NEARMV || mode == NEWMV) ? 1 : 0;
            int const ref = std::max<int>(0, mi.ref_frame[0]);
            int const level = f.filter_levels[mi.segment_id][ref][mode_type];
            if (level == 0)
                continue;
            Strength strength;
            strength.limit = sharpness > 0 ? std::clamp(level >> sharp_shift, 1, 9 - sharpness) : std::max(1, level >> sharp_shift);
            strength.blimit = 2 * (level + 2) + strength.limit;
            strength.thresh = level >> 4;
            int const px = x >> sub_x;
            int const py = y >> sub_y;
            for (int k = 0; k < 4; ++k) {
                Pixel* p = pass == 0 ? buf + static_cast<std::ptrdiff_t>(py + k) * stride + px : buf + static_cast<std::ptrdiff_t>(py) * stride + px + k;
                filter_sample<Pixel>(p, step, strength, filter_size, pic.bit_depth);
            }
        }
    }
}

template<typename Pixel>
void filter_rows(FrameState const& f, int sb_row_start, int sb_row_end)
{
    for (int sb_row = sb_row_start; sb_row < sb_row_end; ++sb_row) {
        for (int sb_col = 0; sb_col < f.sb64_cols; ++sb_col) {
            for (int plane = 0; plane < 3; ++plane) {
                for (int pass = 0; pass < 2; ++pass)
                    superblock<Pixel>(f, plane, pass, sb_row * 8, sb_col * 8);
            }
        }
    }
}

}

void loop_filter_rows(FrameState const& f, int sb_row_start, int sb_row_end)
{
    if (f.high_bit_depth)
        filter_rows<std::uint16_t>(f, sb_row_start, sb_row_end);
    else
        filter_rows<std::uint8_t>(f, sb_row_start, sb_row_end);
}

}
