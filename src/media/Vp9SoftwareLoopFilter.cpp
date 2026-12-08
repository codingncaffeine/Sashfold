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

// The filter (8.8.5) across `count` positions of one edge that share its
// strength and largest size: `p` points at the first position's q0, the
// samples across the edge `across` apart and the positions `along` apart.
// Each position's masks choose among the narrow filter, the 8-tap and the
// 16-tap one; all three are computed for every position and the choice
// made without a branch, so the positions run side by side in vector
// registers.
template<typename Pixel, int FilterSize>
void filter_span(Pixel* p, std::ptrdiff_t across, std::ptrdiff_t along, int count, Strength const& s, int bit_depth)
{
    constexpr int max_count = 64;
    constexpr int reach = FilterSize == TX_16X16 ? 8 : 4; // samples read each side
    alignas(32) int v[16][max_count];
    for (int k = -reach; k < reach; ++k) {
        Pixel const* src = p + k * across;
        for (int i = 0; i < count; ++i)
            v[k + 8][i] = src[i * along];
    }
    int const shift = bit_depth - 8;
    int const thresh = s.thresh << shift;
    int const limit = s.limit << shift;
    int const blimit = s.blimit << shift;
    int const flat_threshold = 1 << shift;
    int const low = -(1 << (bit_depth - 1));
    int const high = (1 << (bit_depth - 1)) - 1;
    int const offset = 0x80 << shift;
    alignas(32) int out[16][max_count];

    for (int i = 0; i < count; ++i) {
        int const p3 = v[4][i], p2 = v[5][i], p1 = v[6][i], p0 = v[7][i];
        int const q0 = v[8][i], q1 = v[9][i], q2 = v[10][i], q3 = v[11][i];
        auto const ad = [](int a, int b) { return a > b ? a - b : b - a; };
        // 1 when the difference of a and b is within `limit`: an int, for the
        // masks to combine without a branch.
        auto const near = [](int a, int b, int within) { return (a > b ? a - b : b - a) <= within ? 1 : 0; };
        int const hev = 1 - (near(p1, p0, thresh) & near(q1, q0, thresh));
        int const mask = near(p3, p2, limit) & near(p2, p1, limit) & near(p1, p0, limit) & near(q1, q0, limit) & near(q2, q1, limit) & near(q3, q2, limit)
            & (ad(p0, q0) * 2 + ad(p1, q1) / 2 <= blimit ? 1 : 0);
        // The narrow filter (8.8.5.2).
        auto const clamp4 = [low, high](int x) { return x < low ? low : (x > high ? high : x); };
        int const ps1 = p1 - offset, ps0 = p0 - offset, qs0 = q0 - offset, qs1 = q1 - offset;
        int filter = hev ? clamp4(ps1 - qs1) : 0;
        filter = clamp4(filter + 3 * (qs0 - ps0));
        int const filter1 = clamp4(filter + 4) >> 3;
        int const filter2 = clamp4(filter + 3) >> 3;
        int const half = (filter1 + 1) >> 1;
        int const n_q0 = clamp4(qs0 - filter1) + offset;
        int const n_p0 = clamp4(ps0 + filter2) + offset;
        int const n_q1 = hev ? q1 : clamp4(qs1 - half) + offset;
        int const n_p1 = hev ? p1 : clamp4(ps1 + half) + offset;
        if constexpr (FilterSize == TX_4X4) {
            out[6][i] = mask ? n_p1 : p1;
            out[7][i] = mask ? n_p0 : p0;
            out[8][i] = mask ? n_q0 : q0;
            out[9][i] = mask ? n_q1 : q1;
        } else {
            int const flat = near(p1, p0, flat_threshold) & near(q1, q0, flat_threshold) & near(p2, p0, flat_threshold) & near(q2, q0, flat_threshold)
                & near(p3, p0, flat_threshold) & near(q3, q0, flat_threshold);
            // The 8-tap filter (8.8.5.3, log2Size 3): positions -3 to 2.
            int w8[6];
            {
                auto const at = [&](int k) { return v[std::clamp(k, -4, 3) + 8][i]; };
                int sum = 0;
                for (int j = -3; j <= 3; ++j)
                    sum += at(-3 + j);
                for (int k = -3; k < 3; ++k) {
                    w8[k + 3] = (at(k) + sum + 4) >> 3;
                    sum += at(k + 4) - at(k - 3);
                }
            }
            int flat2 = 0;
            int w16[14] {};
            if constexpr (FilterSize == TX_16X16) {
                int const p4 = v[3][i], p5 = v[2][i], p6 = v[1][i], p7 = v[0][i];
                int const q4 = v[12][i], q5 = v[13][i], q6 = v[14][i], q7 = v[15][i];
                flat2 = near(p7, p0, flat_threshold) & near(q7, q0, flat_threshold) & near(p6, p0, flat_threshold) & near(q6, q0, flat_threshold)
                    & near(p5, p0, flat_threshold) & near(q5, q0, flat_threshold) & near(p4, p0, flat_threshold) & near(q4, q0, flat_threshold);
                // The 16-tap filter (log2Size 4): positions -7 to 6.
                auto const at = [&](int k) { return v[std::clamp(k, -8, 7) + 8][i]; };
                int sum = 0;
                for (int j = -7; j <= 7; ++j)
                    sum += at(-7 + j);
                for (int k = -7; k < 7; ++k) {
                    w16[k + 7] = (at(k) + sum + 8) >> 4;
                    sum += at(k + 8) - at(k - 7);
                }
            }
            int const use16 = mask & flat & flat2;
            int const use8 = mask & flat & (1 - flat2);
            int const use4 = mask & (1 - flat);
            for (int k = -reach + 1; k < reach - 1; ++k) {
                int value = v[k + 8][i];
                if (k >= -2 && k <= 1) {
                    int const narrow = k == -2 ? n_p1 : (k == -1 ? n_p0 : (k == 0 ? n_q0 : n_q1));
                    value = use4 ? narrow : value;
                }
                if (k >= -3 && k <= 2)
                    value = use8 ? w8[k + 3] : value;
                if constexpr (FilterSize == TX_16X16)
                    value = use16 ? w16[k + 7] : value;
                out[k + 8][i] = value;
            }
        }
    }
    int const first = FilterSize == TX_4X4 ? -2 : -reach + 1;
    int const last = FilterSize == TX_4X4 ? 1 : reach - 2;
    for (int k = first; k <= last; ++k) {
        Pixel* dst = p + k * across;
        for (int i = 0; i < count; ++i)
            dst[i * along] = static_cast<Pixel>(out[k + 8][i]);
    }
}

template<typename Pixel>
void filter_span(Pixel* p, std::ptrdiff_t across, std::ptrdiff_t along, int count, Strength const& s, int filter_size, int bit_depth)
{
    if (filter_size == TX_4X4)
        filter_span<Pixel, TX_4X4>(p, across, along, count, s, bit_depth);
    else if (filter_size == TX_8X8)
        filter_span<Pixel, TX_8X8>(p, across, along, count, s, bit_depth);
    else
        filter_span<Pixel, TX_16X16>(p, across, along, count, s, bit_depth);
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
    std::ptrdiff_t const across = pass == 0 ? 1 : stride;
    std::ptrdiff_t const along = pass == 0 ? stride : 1;
    int const sharpness = h.loop_filter.sharpness;
    int const sharp_shift = sharpness > 4 ? 2 : (sharpness > 0 ? 1 : 0);

    for (int edge = 0; edge < (16 >> sub); ++edge) {
        // Runs of four positions that share a level and size, filtered as one span.
        Pixel* span = nullptr;
        int span_count = 0;
        int span_level = 0;
        int span_size = 0;
        auto const flush = [&] {
            if (span_count > 0) {
                Strength strength;
                strength.limit = sharpness > 0 ? std::clamp(span_level >> sharp_shift, 1, 9 - sharpness) : std::max(1, span_level >> sharp_shift);
                strength.blimit = 2 * (span_level + 2) + strength.limit;
                strength.thresh = span_level >> 4;
                filter_span<Pixel>(span, across, along, span_count, strength, span_size, pic.bit_depth);
            }
            span_count = 0;
        };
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
            if (!apply) {
                flush();
                continue;
            }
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
            if (level == 0) {
                flush();
                continue;
            }
            if (span_count > 0 && (level != span_level || filter_size != span_size))
                flush();
            if (span_count == 0) {
                span = buf + static_cast<std::ptrdiff_t>(y >> sub_y) * stride + (x >> sub_x);
                span_level = level;
                span_size = filter_size;
            }
            span_count += 4;
        }
        flush();
    }
}

}

void loop_filter_superblock(FrameState const& f, int sb_row, int sb_col)
{
    for (int plane = 0; plane < 3; ++plane) {
        for (int pass = 0; pass < 2; ++pass) {
            if (f.high_bit_depth)
                superblock<std::uint16_t>(f, plane, pass, sb_row * 8, sb_col * 8);
            else
                superblock<std::uint8_t>(f, plane, pass, sb_row * 8, sb_col * 8);
        }
    }
}

}
