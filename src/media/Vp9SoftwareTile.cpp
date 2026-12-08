#include "media/Vp9Data.h"
#include "media/Vp9SoftwareInternal.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

// A tile's syntax (sections 6.4 and 6.5) with the probabilities each
// element is read with (9.3.2) and the counts it adds to (9.3.4).

namespace sashfold::media::vp9 {

using namespace vp9data;

namespace trees {
std::int8_t const partition[6] = { -PARTITION_NONE, 2, -PARTITION_HORZ, 4, -PARTITION_VERT, -PARTITION_SPLIT };
std::int8_t const cols_partition[2] = { -PARTITION_HORZ, -PARTITION_SPLIT };
std::int8_t const rows_partition[2] = { -PARTITION_VERT, -PARTITION_SPLIT };
std::int8_t const intra_mode[18] = { -DC_PRED, 2, -TM_PRED, 4, -V_PRED, 6, 8, 12, -H_PRED, 10, -D135_PRED, -D117_PRED, -D45_PRED, 14,
    -D63_PRED, 16, -D153_PRED, -D207_PRED };
std::int8_t const segment[14] = { 2, 4, 6, 8, 10, 12, 0, -1, -2, -3, -4, -5, -6, -7 };
std::int8_t const tx_size_32[6] = { -TX_4X4, 2, -TX_8X8, 4, -TX_16X16, -TX_32X32 };
std::int8_t const tx_size_16[4] = { -TX_4X4, 2, -TX_8X8, -TX_16X16 };
std::int8_t const tx_size_8[2] = { -TX_4X4, -TX_8X8 };
std::int8_t const inter_mode[6] = { -(ZEROMV - NEARESTMV), 2, -(NEARESTMV - NEARESTMV), 4, -(NEARMV - NEARESTMV), -(NEWMV - NEARESTMV) };
std::int8_t const interp_filter[4] = { -0, 2, -1, -2 }; // EIGHTTAP, EIGHTTAP_SMOOTH, EIGHTTAP_SHARP
std::int8_t const mv_joint[6] = { -0, 2, -1, 4, -2, -3 };
std::int8_t const mv_class[20] = { -0, 2, -1, 4, 6, 8, -2, -3, 10, 12, -4, -5, -6, 14, 16, 18, -7, -8, -9, -10 };
std::int8_t const mv_fr[6] = { -0, 2, -1, 4, -2, -3 };
std::int8_t const token[20] = { -0, 2, -1, 4, 6, 10, -2, 8, -3, -4, 12, 14, -5, -6, 16, 18, -7, -8, -9, -10 };
}

namespace {

constexpr int mv_border = 128; // MV_BORDER
constexpr int borderinpixels = 160;
constexpr int interp_extend = 4;
constexpr int companded_mvref_thresh = 8;

bool use_mv_hp(Mv mv)
{
    return (std::abs(mv.row) >> 3) < companded_mvref_thresh && (std::abs(mv.col) >> 3) < companded_mvref_thresh;
}

}

TileDecoder::TileDecoder(FrameState const& frame)
    : f(frame)
{
}

bool TileDecoder::decode(std::span<std::uint8_t const> data, int mi_row_start, int mi_row_end, int mi_col_start, int mi_col_end)
{
    if (!m_bool.init(data))
        return false;
    m_corrupt = false;
    m_mi_col_start = mi_col_start;
    m_mi_col_end = mi_col_end;
    for (int r = mi_row_start; r < mi_row_end; r += 8) {
        std::memset(m_left_nonzero, 0, sizeof m_left_nonzero);
        std::memset(m_left_partition, 0, sizeof m_left_partition);
        std::memset(m_left_seg_pred, 0, sizeof m_left_seg_pred);
        for (int c = mi_col_start; c < mi_col_end && !m_corrupt; c += 8)
            decode_partition(r, c, BLOCK_64X64);
        if (on_row)
            on_row((r >> 3) + 1);
        if (m_corrupt)
            return false;
    }
    return true;
}

void TileDecoder::decode_partition(int r, int c, int bsize)
{
    if (r >= f.mi_rows || c >= f.mi_cols || m_corrupt)
        return;
    int const num8x8 = num_8x8_blocks_wide_lookup[bsize];
    int const half = num8x8 >> 1;
    bool const has_rows = (r + half) < f.mi_rows;
    bool const has_cols = (c + half) < f.mi_cols;

    int const bsl = mi_width_log2_lookup[bsize];
    int const boffset = 3 - bsl;
    int above = 0;
    int left = 0;
    for (int i = 0; i < num8x8; ++i) {
        above |= f.above_partition[c + i];
        left |= m_left_partition[(r + i) & 7];
    }
    above = (above & (1 << boffset)) > 0;
    left = (left & (1 << boffset)) > 0;
    int const ctx = bsl * 4 + left * 2 + above;
    std::uint8_t const* probs = f.header->intra() ? kf_partition_probs[ctx] : f.probs->partition[ctx];
    int partition;
    if (has_rows && has_cols)
        partition = m_bool.tree(trees::partition, probs);
    else if (has_cols)
        partition = m_bool.read(probs[1]) ? PARTITION_SPLIT : PARTITION_HORZ;
    else if (has_rows)
        partition = m_bool.read(probs[2]) ? PARTITION_SPLIT : PARTITION_VERT;
    else
        partition = PARTITION_SPLIT;
    counts.partition[ctx][partition]++;

    int const subsize = subsize_lookup[partition][bsize];
    if (subsize < BLOCK_8X8 || partition == PARTITION_NONE) {
        decode_block(r, c, subsize);
    } else if (partition == PARTITION_HORZ) {
        decode_block(r, c, subsize);
        if (has_rows)
            decode_block(r + half, c, subsize);
    } else if (partition == PARTITION_VERT) {
        decode_block(r, c, subsize);
        if (has_cols)
            decode_block(r, c + half, subsize);
    } else {
        decode_partition(r, c, subsize);
        decode_partition(r, c + half, subsize);
        decode_partition(r + half, c, subsize);
        decode_partition(r + half, c + half, subsize);
    }
    if (bsize == BLOCK_8X8 || partition != PARTITION_SPLIT) {
        auto const above_value = static_cast<std::uint8_t>(15 >> b_width_log2_lookup[subsize]);
        auto const left_value = static_cast<std::uint8_t>(15 >> b_height_log2_lookup[subsize]);
        for (int i = 0; i < num8x8; ++i) {
            f.above_partition[c + i] = above_value;
            m_left_partition[(r + i) & 7] = left_value;
        }
    }
}

void TileDecoder::decode_block(int r, int c, int subsize)
{
    // A block whose chroma would have no size of its own (twice as tall as
    // wide, at 4:2:2): the stream is not one a conforming encoder makes
    // (7.4.3), and the frame is given up on, as the reference decoder does.
    if (m_corrupt || (subsize >= BLOCK_8X8 && ss_size_lookup[subsize][f.header->subsampling_x][f.header->subsampling_y] == BLOCK_INVALID)) {
        m_corrupt = true;
        return;
    }
    m_mi_row = r;
    m_mi_col = c;
    m_mi_size = subsize;
    m_avail_u = r > 0;
    m_avail_l = c > m_mi_col_start;
    m_above = m_avail_u ? &f.mode_at(r - 1, c) : nullptr;
    m_left = m_avail_l ? &f.mode_at(r, c - 1) : nullptr;
    m_block = ModeInfo {};
    m_block.size = static_cast<std::uint8_t>(subsize);
    if (f.header->intra())
        intra_frame_mode_info();
    else
        inter_frame_mode_info();
    m_eob_total = 0;
    residual();
    if (m_is_inter && subsize >= BLOCK_8X8 && m_eob_total == 0)
        m_block.skip = 1;

    int const rows = std::min<int>(num_8x8_blocks_high_lookup[subsize], f.mi_rows - r);
    int const cols = std::min<int>(num_8x8_blocks_wide_lookup[subsize], f.mi_cols - c);
    for (int y = 0; y < rows; ++y) {
        ModeInfo* row = &f.mode_at(r + y, c);
        std::uint8_t* segments = f.segment_ids + static_cast<std::size_t>(r + y) * static_cast<std::size_t>(f.mi_cols) + static_cast<std::size_t>(c);
        for (int x = 0; x < cols; ++x) {
            row[x] = m_block;
            segments[x] = m_block.segment_id;
        }
    }
}

bool TileDecoder::seg_feature_active(int feature) const
{
    Vp9Segmentation const& seg = f.header->segmentation;
    return seg.enabled && seg.feature_enabled[m_block.segment_id][static_cast<std::size_t>(feature)];
}

void TileDecoder::intra_segment_id()
{
    Vp9Segmentation const& seg = f.header->segmentation;
    if (seg.enabled && seg.update_map)
        m_block.segment_id = static_cast<std::uint8_t>(m_bool.tree(trees::segment, seg.tree_probs.data()));
    else
        m_block.segment_id = 0;
}

int TileDecoder::get_segment_id() const
{
    int const bw = num_8x8_blocks_wide_lookup[m_mi_size];
    int const bh = num_8x8_blocks_high_lookup[m_mi_size];
    int const xmis = std::min(f.mi_cols - m_mi_col, bw);
    int const ymis = std::min(f.mi_rows - m_mi_row, bh);
    int seg = 7;
    for (int y = 0; y < ymis; ++y) {
        std::uint8_t const* row = f.prev_segment_ids + static_cast<std::size_t>(m_mi_row + y) * static_cast<std::size_t>(f.mi_cols) + static_cast<std::size_t>(m_mi_col);
        for (int x = 0; x < xmis; ++x)
            seg = std::min<int>(seg, row[x]);
    }
    return seg;
}

void TileDecoder::inter_segment_id()
{
    Vp9Segmentation const& seg = f.header->segmentation;
    if (!seg.enabled) {
        m_block.segment_id = 0;
        return;
    }
    int const predicted = get_segment_id();
    if (!seg.update_map) {
        m_block.segment_id = static_cast<std::uint8_t>(predicted);
        return;
    }
    if (!seg.temporal_update) {
        m_block.segment_id = static_cast<std::uint8_t>(m_bool.tree(trees::segment, seg.tree_probs.data()));
        return;
    }
    int const ctx = m_left_seg_pred[m_mi_row & 7] + f.above_seg_pred[m_mi_col];
    bool const predicted_flag = m_bool.read(seg.pred_probs[static_cast<std::size_t>(ctx)]);
    m_block.segment_id = static_cast<std::uint8_t>(predicted_flag ? predicted : m_bool.tree(trees::segment, seg.tree_probs.data()));
    for (int i = 0; i < num_8x8_blocks_wide_lookup[m_mi_size]; ++i)
        f.above_seg_pred[m_mi_col + i] = predicted_flag;
    for (int i = 0; i < num_8x8_blocks_high_lookup[m_mi_size]; ++i)
        m_left_seg_pred[(m_mi_row + i) & 7] = predicted_flag;
}

void TileDecoder::read_skip()
{
    if (seg_feature_active(SEG_LVL_SKIP)) {
        m_block.skip = 1;
        return;
    }
    int ctx = 0;
    if (m_avail_u)
        ctx += m_above->skip;
    if (m_avail_l)
        ctx += m_left->skip;
    m_block.skip = m_bool.read(f.probs->skip[ctx]);
    counts.skip[ctx][m_block.skip]++;
}

void TileDecoder::read_tx_size(bool allow_select)
{
    int const max_tx_size = max_txsize_lookup[m_mi_size];
    if (allow_select && f.tx_mode == TX_MODE_SELECT && m_mi_size >= BLOCK_8X8) {
        int above = max_tx_size;
        int left = max_tx_size;
        if (m_avail_u && !m_above->skip)
            above = m_above->tx_size;
        if (m_avail_l && !m_left->skip)
            left = m_left->tx_size;
        if (!m_avail_l)
            left = above;
        if (!m_avail_u)
            above = left;
        int const ctx = (above + left) > max_tx_size;
        std::int8_t const* tree = max_tx_size == TX_32X32 ? trees::tx_size_32 : (max_tx_size == TX_16X16 ? trees::tx_size_16 : trees::tx_size_8);
        int const tx_size = m_bool.tree(tree, f.probs->tx[max_tx_size][ctx]);
        counts.tx[max_tx_size][ctx][tx_size]++;
        m_block.tx_size = static_cast<std::uint8_t>(tx_size);
    } else {
        m_block.tx_size = static_cast<std::uint8_t>(std::min<int>(max_tx_size, tx_mode_to_biggest_tx_size[f.tx_mode]));
    }
}

void TileDecoder::intra_frame_mode_info()
{
    intra_segment_id();
    read_skip();
    read_tx_size(true);
    m_block.ref_frame[0] = INTRA_FRAME;
    m_block.ref_frame[1] = NONE;
    m_is_inter = false;
    if (m_mi_size >= BLOCK_8X8) {
        int const above_mode = m_avail_u ? m_above->sub_modes[2] : DC_PRED;
        int const left_mode = m_avail_l ? m_left->sub_modes[1] : DC_PRED;
        int const mode = m_bool.tree(trees::intra_mode, kf_y_mode_probs[above_mode][left_mode]);
        m_block.y_mode = static_cast<std::uint8_t>(mode);
        std::fill(std::begin(m_block.sub_modes), std::end(m_block.sub_modes), static_cast<std::uint8_t>(mode));
    } else {
        int const num4x4w = num_4x4_blocks_wide_lookup[m_mi_size];
        int const num4x4h = num_4x4_blocks_high_lookup[m_mi_size];
        int mode = DC_PRED;
        for (int idy = 0; idy < 2; idy += num4x4h) {
            for (int idx = 0; idx < 2; idx += num4x4w) {
                int const above_mode = idy ? m_block.sub_modes[idx] : (m_avail_u ? m_above->sub_modes[2 + idx] : DC_PRED);
                int const left_mode = idx ? m_block.sub_modes[idy * 2] : (m_avail_l ? m_left->sub_modes[1 + idy * 2] : DC_PRED);
                mode = m_bool.tree(trees::intra_mode, kf_y_mode_probs[above_mode][left_mode]);
                for (int y2 = 0; y2 < num4x4h; ++y2) {
                    for (int x2 = 0; x2 < num4x4w; ++x2)
                        m_block.sub_modes[(idy + y2) * 2 + idx + x2] = static_cast<std::uint8_t>(mode);
                }
            }
        }
        m_block.y_mode = static_cast<std::uint8_t>(mode);
    }
    m_uv_mode = m_bool.tree(trees::intra_mode, kf_uv_mode_probs[m_block.y_mode]);
}

void TileDecoder::read_is_inter()
{
    if (seg_feature_active(SEG_LVL_REF_FRAME)) {
        m_is_inter = f.header->segmentation.feature_data[m_block.segment_id][SEG_LVL_REF_FRAME] != INTRA_FRAME;
        return;
    }
    int ctx;
    if (m_avail_u && m_avail_l)
        ctx = (m_left_intra && m_above_intra) ? 3 : (m_left_intra || m_above_intra);
    else if (m_avail_u || m_avail_l)
        ctx = 2 * (m_avail_u ? m_above_intra : m_left_intra);
    else
        ctx = 0;
    m_is_inter = m_bool.read(f.probs->is_inter[ctx]);
    counts.is_inter[ctx][m_is_inter]++;
}

void TileDecoder::inter_frame_mode_info()
{
    m_left_ref[0] = m_avail_l ? m_left->ref_frame[0] : INTRA_FRAME;
    m_above_ref[0] = m_avail_u ? m_above->ref_frame[0] : INTRA_FRAME;
    m_left_ref[1] = m_avail_l ? m_left->ref_frame[1] : NONE;
    m_above_ref[1] = m_avail_u ? m_above->ref_frame[1] : NONE;
    m_left_intra = m_left_ref[0] <= INTRA_FRAME;
    m_above_intra = m_above_ref[0] <= INTRA_FRAME;
    m_left_single = m_left_ref[1] <= NONE;
    m_above_single = m_above_ref[1] <= NONE;
    inter_segment_id();
    read_skip();
    read_is_inter();
    read_tx_size(!m_block.skip || !m_is_inter);
    if (m_is_inter)
        inter_block_mode_info();
    else
        intra_block_mode_info();
}

void TileDecoder::intra_block_mode_info()
{
    m_block.ref_frame[0] = INTRA_FRAME;
    m_block.ref_frame[1] = NONE;
    if (m_mi_size >= BLOCK_8X8) {
        int const ctx = size_group_lookup[m_mi_size];
        int const mode = m_bool.tree(trees::intra_mode, f.probs->y_mode[ctx]);
        counts.intra_mode[ctx][mode]++;
        m_block.y_mode = static_cast<std::uint8_t>(mode);
        std::fill(std::begin(m_block.sub_modes), std::end(m_block.sub_modes), static_cast<std::uint8_t>(mode));
    } else {
        int const num4x4w = num_4x4_blocks_wide_lookup[m_mi_size];
        int const num4x4h = num_4x4_blocks_high_lookup[m_mi_size];
        int mode = DC_PRED;
        for (int idy = 0; idy < 2; idy += num4x4h) {
            for (int idx = 0; idx < 2; idx += num4x4w) {
                mode = m_bool.tree(trees::intra_mode, f.probs->y_mode[0]);
                counts.intra_mode[0][mode]++;
                for (int y2 = 0; y2 < num4x4h; ++y2) {
                    for (int x2 = 0; x2 < num4x4w; ++x2)
                        m_block.sub_modes[(idy + y2) * 2 + idx + x2] = static_cast<std::uint8_t>(mode);
                }
            }
        }
        m_block.y_mode = static_cast<std::uint8_t>(mode);
    }
    m_uv_mode = m_bool.tree(trees::intra_mode, f.probs->uv_mode[m_block.y_mode]);
    counts.uv_mode[m_block.y_mode][m_uv_mode]++;
}

void TileDecoder::read_ref_frames()
{
    if (seg_feature_active(SEG_LVL_REF_FRAME)) {
        m_block.ref_frame[0] = static_cast<std::int8_t>(f.header->segmentation.feature_data[m_block.segment_id][SEG_LVL_REF_FRAME]);
        m_block.ref_frame[1] = NONE;
        return;
    }
    auto const& sign_bias = f.header->ref_sign_bias;
    int comp_mode = f.reference_mode;
    if (f.reference_mode == REFERENCE_MODE_SELECT) {
        int const fixed = f.comp_fixed_ref;
        int ctx;
        if (m_avail_u && m_avail_l) {
            if (m_above_single && m_left_single)
                ctx = (m_above_ref[0] == fixed) ^ (m_left_ref[0] == fixed);
            else if (m_above_single)
                ctx = 2 + (m_above_ref[0] == fixed || m_above_intra);
            else if (m_left_single)
                ctx = 2 + (m_left_ref[0] == fixed || m_left_intra);
            else
                ctx = 4;
        } else if (m_avail_u) {
            ctx = m_above_single ? m_above_ref[0] == fixed : 3;
        } else if (m_avail_l) {
            ctx = m_left_single ? m_left_ref[0] == fixed : 3;
        } else {
            ctx = 1;
        }
        comp_mode = m_bool.read(f.probs->comp_mode[ctx]);
        counts.comp_mode[ctx][comp_mode]++;
    }
    if (comp_mode == COMPOUND_REFERENCE) {
        int const fix_ref_idx = sign_bias[static_cast<std::size_t>(f.comp_fixed_ref)];
        int const var_ref_idx = !fix_ref_idx;
        int const var1 = f.comp_var_ref[1];
        int ctx;
        if (m_avail_u && m_avail_l) {
            if (m_above_intra && m_left_intra) {
                ctx = 2;
            } else if (m_left_intra) {
                ctx = m_above_single ? 1 + 2 * (m_above_ref[0] != var1) : 1 + 2 * (m_above_ref[var_ref_idx] != var1);
            } else if (m_above_intra) {
                ctx = m_left_single ? 1 + 2 * (m_left_ref[0] != var1) : 1 + 2 * (m_left_ref[var_ref_idx] != var1);
            } else {
                int const vrfa = m_above_single ? m_above_ref[0] : m_above_ref[var_ref_idx];
                int const vrfl = m_left_single ? m_left_ref[0] : m_left_ref[var_ref_idx];
                if (vrfa == vrfl && var1 == vrfa) {
                    ctx = 0;
                } else if (m_left_single && m_above_single) {
                    if ((vrfa == f.comp_fixed_ref && vrfl == f.comp_var_ref[0]) || (vrfl == f.comp_fixed_ref && vrfa == f.comp_var_ref[0]))
                        ctx = 4;
                    else if (vrfa == vrfl)
                        ctx = 3;
                    else
                        ctx = 1;
                } else if (m_left_single || m_above_single) {
                    int const vrfc = m_left_single ? vrfa : vrfl;
                    int const rfs = m_above_single ? vrfa : vrfl;
                    if (vrfc == var1 && rfs != var1)
                        ctx = 1;
                    else if (rfs == var1 && vrfc != var1)
                        ctx = 2;
                    else
                        ctx = 4;
                } else if (vrfa == vrfl) {
                    ctx = 4;
                } else {
                    ctx = 2;
                }
            }
        } else if (m_avail_u) {
            if (m_above_intra)
                ctx = 2;
            else
                ctx = m_above_single ? 3 * (m_above_ref[0] != var1) : 4 * (m_above_ref[var_ref_idx] != var1);
        } else if (m_avail_l) {
            if (m_left_intra)
                ctx = 2;
            else
                ctx = m_left_single ? 3 * (m_left_ref[0] != var1) : 4 * (m_left_ref[var_ref_idx] != var1);
        } else {
            ctx = 2;
        }
        int const comp_ref = m_bool.read(f.probs->comp_ref[ctx]);
        counts.comp_ref[ctx][comp_ref]++;
        m_block.ref_frame[fix_ref_idx] = static_cast<std::int8_t>(f.comp_fixed_ref);
        m_block.ref_frame[var_ref_idx] = static_cast<std::int8_t>(f.comp_var_ref[comp_ref]);
        return;
    }

    // single_ref_p1
    int ctx;
    if (m_avail_u && m_avail_l) {
        if (m_above_intra && m_left_intra) {
            ctx = 2;
        } else if (m_left_intra) {
            ctx = m_above_single ? 4 * (m_above_ref[0] == LAST_FRAME) : 1 + (m_above_ref[0] == LAST_FRAME || m_above_ref[1] == LAST_FRAME);
        } else if (m_above_intra) {
            ctx = m_left_single ? 4 * (m_left_ref[0] == LAST_FRAME) : 1 + (m_left_ref[0] == LAST_FRAME || m_left_ref[1] == LAST_FRAME);
        } else if (m_above_single && m_left_single) {
            ctx = 2 * (m_above_ref[0] == LAST_FRAME) + 2 * (m_left_ref[0] == LAST_FRAME);
        } else if (!m_above_single && !m_left_single) {
            ctx = 1 + (m_above_ref[0] == LAST_FRAME || m_above_ref[1] == LAST_FRAME || m_left_ref[0] == LAST_FRAME || m_left_ref[1] == LAST_FRAME);
        } else {
            int const rfs = m_above_single ? m_above_ref[0] : m_left_ref[0];
            int const crf1 = m_above_single ? m_left_ref[0] : m_above_ref[0];
            int const crf2 = m_above_single ? m_left_ref[1] : m_above_ref[1];
            if (rfs == LAST_FRAME)
                ctx = 3 + (crf1 == LAST_FRAME || crf2 == LAST_FRAME);
            else
                ctx = crf1 == LAST_FRAME || crf2 == LAST_FRAME;
        }
    } else if (m_avail_u) {
        if (m_above_intra)
            ctx = 2;
        else
            ctx = m_above_single ? 4 * (m_above_ref[0] == LAST_FRAME) : 1 + (m_above_ref[0] == LAST_FRAME || m_above_ref[1] == LAST_FRAME);
    } else if (m_avail_l) {
        if (m_left_intra)
            ctx = 2;
        else
            ctx = m_left_single ? 4 * (m_left_ref[0] == LAST_FRAME) : 1 + (m_left_ref[0] == LAST_FRAME || m_left_ref[1] == LAST_FRAME);
    } else {
        ctx = 2;
    }
    int const p1 = m_bool.read(f.probs->single_ref[ctx][0]);
    counts.single_ref[ctx][0][p1]++;
    m_block.ref_frame[1] = NONE;
    if (!p1) {
        m_block.ref_frame[0] = LAST_FRAME;
        return;
    }
    // single_ref_p2
    if (m_avail_u && m_avail_l) {
        if (m_above_intra && m_left_intra) {
            ctx = 2;
        } else if (m_left_intra) {
            if (m_above_single)
                ctx = m_above_ref[0] == LAST_FRAME ? 3 : 4 * (m_above_ref[0] == GOLDEN_FRAME);
            else
                ctx = 1 + 2 * (m_above_ref[0] == GOLDEN_FRAME || m_above_ref[1] == GOLDEN_FRAME);
        } else if (m_above_intra) {
            if (m_left_single)
                ctx = m_left_ref[0] == LAST_FRAME ? 3 : 4 * (m_left_ref[0] == GOLDEN_FRAME);
            else
                ctx = 1 + 2 * (m_left_ref[0] == GOLDEN_FRAME || m_left_ref[1] == GOLDEN_FRAME);
        } else if (m_above_single && m_left_single) {
            if (m_above_ref[0] == LAST_FRAME && m_left_ref[0] == LAST_FRAME)
                ctx = 3;
            else if (m_above_ref[0] == LAST_FRAME)
                ctx = 4 * (m_left_ref[0] == GOLDEN_FRAME);
            else if (m_left_ref[0] == LAST_FRAME)
                ctx = 4 * (m_above_ref[0] == GOLDEN_FRAME);
            else
                ctx = 2 * (m_above_ref[0] == GOLDEN_FRAME) + 2 * (m_left_ref[0] == GOLDEN_FRAME);
        } else if (!m_above_single && !m_left_single) {
            if (m_above_ref[0] == m_left_ref[0] && m_above_ref[1] == m_left_ref[1])
                ctx = 3 * (m_above_ref[0] == GOLDEN_FRAME || m_above_ref[1] == GOLDEN_FRAME);
            else
                ctx = 2;
        } else {
            int const rfs = m_above_single ? m_above_ref[0] : m_left_ref[0];
            int const crf1 = m_above_single ? m_left_ref[0] : m_above_ref[0];
            int const crf2 = m_above_single ? m_left_ref[1] : m_above_ref[1];
            if (rfs == GOLDEN_FRAME)
                ctx = 3 + (crf1 == GOLDEN_FRAME || crf2 == GOLDEN_FRAME);
            else if (rfs == ALTREF_FRAME)
                ctx = crf1 == GOLDEN_FRAME || crf2 == GOLDEN_FRAME;
            else
                ctx = 1 + 2 * (crf1 == GOLDEN_FRAME || crf2 == GOLDEN_FRAME);
        }
    } else if (m_avail_u) {
        if (m_above_intra || (m_above_ref[0] == LAST_FRAME && m_above_single))
            ctx = 2;
        else if (m_above_single)
            ctx = 4 * (m_above_ref[0] == GOLDEN_FRAME);
        else
            ctx = 3 * (m_above_ref[0] == GOLDEN_FRAME || m_above_ref[1] == GOLDEN_FRAME);
    } else if (m_avail_l) {
        if (m_left_intra || (m_left_ref[0] == LAST_FRAME && m_left_single))
            ctx = 2;
        else if (m_left_single)
            ctx = 4 * (m_left_ref[0] == GOLDEN_FRAME);
        else
            ctx = 3 * (m_left_ref[0] == GOLDEN_FRAME || m_left_ref[1] == GOLDEN_FRAME);
    } else {
        ctx = 2;
    }
    int const p2 = m_bool.read(f.probs->single_ref[ctx][1]);
    counts.single_ref[ctx][1][p2]++;
    m_block.ref_frame[0] = p2 ? ALTREF_FRAME : GOLDEN_FRAME;
}

// Motion vector prediction (section 6.5).

namespace {

struct Edges {
    int top, bottom, left, right; // in 1/8 sample
};

Edges block_edges(FrameState const& f, int mi_row, int mi_col, int mi_size)
{
    int const bh = num_8x8_blocks_high_lookup[mi_size];
    int const bw = num_8x8_blocks_wide_lookup[mi_size];
    return { -((mi_row * 8) * 8), ((f.mi_rows - bh - mi_row) * 8) * 8, -((mi_col * 8) * 8), ((f.mi_cols - bw - mi_col) * 8) * 8 };
}

Mv clamp_mv(Mv mv, Edges const& e, int border)
{
    return { static_cast<std::int16_t>(std::clamp<int>(mv.row, e.top - border, e.bottom + border)),
        static_cast<std::int16_t>(std::clamp<int>(mv.col, e.left - border, e.right + border)) };
}

}

void TileDecoder::add_mv_ref_list(Mv mv)
{
    if (m_ref_mv_count >= 2)
        return;
    if (m_ref_mv_count > 0 && mv == m_ref_list_mv[0])
        return;
    m_ref_list_mv[m_ref_mv_count++] = mv;
}

void TileDecoder::if_diff_ref_frame_add_mv(std::int8_t const* frames, Mv const* mvs, int ref_frame)
{
    auto const& sign_bias = f.header->ref_sign_bias;
    auto const scale = [&](Mv mv, int cand_frame) {
        if (sign_bias[static_cast<std::size_t>(cand_frame)] != sign_bias[static_cast<std::size_t>(ref_frame)]) {
            mv.row = static_cast<std::int16_t>(-mv.row);
            mv.col = static_cast<std::int16_t>(-mv.col);
        }
        return mv;
    };
    bool const mvs_same = mvs[0] == mvs[1];
    if (frames[0] > INTRA_FRAME && frames[0] != ref_frame)
        add_mv_ref_list(scale(mvs[0], frames[0]));
    if (frames[1] > INTRA_FRAME && frames[1] != ref_frame && !mvs_same)
        add_mv_ref_list(scale(mvs[1], frames[1]));
}

void TileDecoder::find_mv_refs(int ref_frame, int block)
{
    m_ref_mv_count = 0;
    m_ref_list_mv[0] = m_ref_list_mv[1] = Mv {};
    bool different_ref_found = false;
    int context_counter = 0;
    auto const& search = mv_ref_blocks[m_mi_size];
    auto const inside = [this](int r, int c) { return r >= 0 && r < f.mi_rows && c >= m_mi_col_start && c < m_mi_col_end; };

    for (int i = 0; i < 2; ++i) {
        int const r = m_mi_row + search[i][0];
        int const c = m_mi_col + search[i][1];
        if (!inside(r, c))
            continue;
        ModeInfo const& cand = f.mode_at(r, c);
        different_ref_found = true;
        context_counter += mode_2_counter[cand.y_mode];
        for (int j = 0; j < 2; ++j) {
            if (cand.ref_frame[j] == ref_frame) {
                int const idx = block >= 0 ? idx_n_column_to_subblock[block][search[i][1] == 0] : 3;
                add_mv_ref_list(cand.mv[j][idx]);
                break;
            }
        }
    }
    for (int i = 2; i < 8; ++i) {
        int const r = m_mi_row + search[i][0];
        int const c = m_mi_col + search[i][1];
        if (!inside(r, c))
            continue;
        ModeInfo const& cand = f.mode_at(r, c);
        different_ref_found = true;
        for (int j = 0; j < 2; ++j) {
            if (cand.ref_frame[j] == ref_frame) {
                add_mv_ref_list(cand.mv[j][3]);
                break;
            }
        }
    }
    PrevMotion const* prev = f.use_prev_frame_mvs
        ? &f.prev_motion[static_cast<std::size_t>(m_mi_row) * static_cast<std::size_t>(f.mi_cols) + static_cast<std::size_t>(m_mi_col)]
        : nullptr;
    if (prev) {
        for (int j = 0; j < 2; ++j) {
            if (prev->ref_frame[j] == ref_frame) {
                add_mv_ref_list(prev->mv[j]);
                break;
            }
        }
    }
    if (different_ref_found) {
        for (int i = 0; i < 8; ++i) {
            int const r = m_mi_row + search[i][0];
            int const c = m_mi_col + search[i][1];
            if (!inside(r, c))
                continue;
            ModeInfo const& cand = f.mode_at(r, c);
            Mv const mvs[2] { cand.mv[0][3], cand.mv[1][3] };
            if_diff_ref_frame_add_mv(cand.ref_frame, mvs, ref_frame);
        }
    }
    if (prev)
        if_diff_ref_frame_add_mv(prev->ref_frame, prev->mv, ref_frame);
    m_mode_context[ref_frame] = counter_to_context[context_counter];
    Edges const edges = block_edges(f, m_mi_row, m_mi_col, m_mi_size);
    for (Mv& mv : m_ref_list_mv)
        mv = clamp_mv(mv, edges, mv_border);
}

void TileDecoder::find_best_ref_mvs(int ref_list)
{
    Edges const edges = block_edges(f, m_mi_row, m_mi_col, m_mi_size);
    for (Mv& mv : m_ref_list_mv) {
        int row = mv.row;
        int col = mv.col;
        if (!f.header->allow_high_precision_mv || !use_mv_hp(mv)) {
            if (row & 1)
                row += row > 0 ? -1 : 1;
            if (col & 1)
                col += col > 0 ? -1 : 1;
        }
        mv = clamp_mv({ static_cast<std::int16_t>(row), static_cast<std::int16_t>(col) }, edges, (borderinpixels - interp_extend) << 3);
    }
    m_nearest_mv[ref_list] = m_ref_list_mv[0];
    m_near_mv[ref_list] = m_ref_list_mv[1];
    m_best_mv[ref_list] = m_ref_list_mv[0];
}

void TileDecoder::append_sub8x8_mvs(int block, int ref_list)
{
    find_mv_refs(m_block.ref_frame[ref_list], block);
    Mv sub[2] {};
    int dst = 0;
    auto const& block_mvs = m_block.mv[ref_list];
    if (block == 0) {
        sub[dst++] = m_ref_list_mv[0];
        sub[dst++] = m_ref_list_mv[1];
    } else if (block <= 2) {
        sub[dst++] = block_mvs[0];
    } else {
        sub[dst++] = block_mvs[2];
        for (int idx = 1; idx >= 0 && dst < 2; --idx) {
            if (block_mvs[idx] != sub[0])
                sub[dst++] = block_mvs[idx];
        }
    }
    for (int n = 0; n < 2 && dst < 2; ++n) {
        if (m_ref_list_mv[n] != sub[0])
            sub[dst++] = m_ref_list_mv[n];
    }
    if (dst < 2)
        sub[dst++] = Mv {};
    m_nearest_mv[ref_list] = sub[0];
    m_near_mv[ref_list] = sub[1];
}

int TileDecoder::read_mv_component(int comp, bool use_hp)
{
    Probabilities const& p = *f.probs;
    int const sign = m_bool.read(p.mv_sign[comp]);
    counts.mv_sign[comp][sign]++;
    int const mv_class = m_bool.tree(trees::mv_class, p.mv_class[comp]);
    counts.mv_class[comp][mv_class]++;
    int mag;
    if (mv_class == 0) {
        int const class0_bit = m_bool.read(p.mv_class0_bit[comp]);
        counts.mv_class0_bit[comp][class0_bit]++;
        int const fr = m_bool.tree(trees::mv_fr, p.mv_class0_fr[comp][class0_bit]);
        counts.mv_class0_fr[comp][class0_bit][fr]++;
        int const hp = use_hp ? m_bool.read(p.mv_class0_hp[comp]) : 1;
        counts.mv_class0_hp[comp][hp]++;
        mag = ((class0_bit << 3) | (fr << 1) | hp) + 1;
    } else {
        int d = 0;
        for (int i = 0; i < mv_class; ++i) {
            int const bit = m_bool.read(p.mv_bits[comp][i]);
            counts.mv_bits[comp][i][bit]++;
            d |= bit << i;
        }
        mag = 2 << (mv_class + 2);
        int const fr = m_bool.tree(trees::mv_fr, p.mv_fr[comp]);
        counts.mv_fr[comp][fr]++;
        int const hp = use_hp ? m_bool.read(p.mv_hp[comp]) : 1;
        counts.mv_hp[comp][hp]++;
        mag += ((d << 3) | (fr << 1) | hp) + 1;
    }
    return sign ? -mag : mag;
}

void TileDecoder::read_mv(int ref)
{
    bool const use_hp = f.header->allow_high_precision_mv && use_mv_hp(m_best_mv[ref]);
    int diff_row = 0;
    int diff_col = 0;
    int const joint = m_bool.tree(trees::mv_joint, f.probs->mv_joint);
    counts.mv_joint[joint]++;
    if (joint == 2 || joint == 3)
        diff_row = read_mv_component(0, use_hp);
    if (joint == 1 || joint == 3)
        diff_col = read_mv_component(1, use_hp);
    m_mv[ref] = { static_cast<std::int16_t>(m_best_mv[ref].row + diff_row), static_cast<std::int16_t>(m_best_mv[ref].col + diff_col) };
}

void TileDecoder::assign_mv(bool compound)
{
    m_mv[1] = Mv {};
    for (int i = 0; i < 1 + compound; ++i) {
        if (m_block.y_mode == NEWMV)
            read_mv(i);
        else if (m_block.y_mode == NEARESTMV)
            m_mv[i] = m_nearest_mv[i];
        else if (m_block.y_mode == NEARMV)
            m_mv[i] = m_near_mv[i];
        else
            m_mv[i] = Mv {};
    }
}

void TileDecoder::inter_block_mode_info()
{
    read_ref_frames();
    for (int j = 0; j < 2; ++j) {
        if (m_block.ref_frame[j] > INTRA_FRAME) {
            find_mv_refs(m_block.ref_frame[j], -1);
            find_best_ref_mvs(j);
        }
    }
    bool const compound = m_block.ref_frame[1] > INTRA_FRAME;
    int const mode_ctx = m_mode_context[m_block.ref_frame[0]];
    if (seg_feature_active(SEG_LVL_SKIP)) {
        m_block.y_mode = ZEROMV;
    } else if (m_mi_size >= BLOCK_8X8) {
        int const inter_mode = m_bool.tree(trees::inter_mode, f.probs->inter_mode[mode_ctx]);
        counts.inter_mode[mode_ctx][inter_mode]++;
        m_block.y_mode = static_cast<std::uint8_t>(NEARESTMV + inter_mode);
    }
    if (f.header->interp_filter == switchable_filter) {
        int const left_interp = (m_avail_l && m_left_ref[0] > INTRA_FRAME) ? m_left->interp_filter : 3;
        int const above_interp = (m_avail_u && m_above_ref[0] > INTRA_FRAME) ? m_above->interp_filter : 3;
        int ctx;
        if (left_interp == above_interp)
            ctx = left_interp;
        else if (left_interp == 3 && above_interp != 3)
            ctx = above_interp;
        else if (left_interp != 3 && above_interp == 3)
            ctx = left_interp;
        else
            ctx = 3;
        int const filter = m_bool.tree(trees::interp_filter, f.probs->interp_filter[ctx]);
        counts.interp_filter[ctx][filter]++;
        m_block.interp_filter = static_cast<std::uint8_t>(filter);
    } else {
        m_block.interp_filter = static_cast<std::uint8_t>(f.header->interp_filter);
    }
    if (m_mi_size < BLOCK_8X8) {
        int const num4x4w = num_4x4_blocks_wide_lookup[m_mi_size];
        int const num4x4h = num_4x4_blocks_high_lookup[m_mi_size];
        for (int idy = 0; idy < 2; idy += num4x4h) {
            for (int idx = 0; idx < 2; idx += num4x4w) {
                int const inter_mode = m_bool.tree(trees::inter_mode, f.probs->inter_mode[mode_ctx]);
                counts.inter_mode[mode_ctx][inter_mode]++;
                m_block.y_mode = static_cast<std::uint8_t>(NEARESTMV + inter_mode);
                if (m_block.y_mode == NEARESTMV || m_block.y_mode == NEARMV) {
                    for (int j = 0; j < 1 + compound; ++j)
                        append_sub8x8_mvs(idy * 2 + idx, j);
                }
                assign_mv(compound);
                for (int y2 = 0; y2 < num4x4h; ++y2) {
                    for (int x2 = 0; x2 < num4x4w; ++x2) {
                        int const b = (idy + y2) * 2 + idx + x2;
                        for (int list = 0; list < 1 + compound; ++list)
                            m_block.mv[list][b] = m_mv[list];
                    }
                }
            }
        }
    } else {
        assign_mv(compound);
        for (int list = 0; list < 1 + compound; ++list) {
            for (int b = 0; b < 4; ++b)
                m_block.mv[list][b] = m_mv[list];
        }
    }
}

// The residual (sections 6.4.21 to 6.4.26).

void TileDecoder::residual()
{
    Vp9FrameHeader const& h = *f.header;
    int const bsize = m_mi_size < BLOCK_8X8 ? BLOCK_8X8 : m_mi_size;
    int const segment = m_block.segment_id;
    for (int plane = 0; plane < 3; ++plane) {
        int const sub_x = plane > 0 ? h.subsampling_x : 0;
        int const sub_y = plane > 0 ? h.subsampling_y : 0;
        int tx_size = m_block.tx_size;
        if (plane > 0)
            tx_size = m_mi_size < BLOCK_8X8 ? TX_4X4 : std::min<int>(tx_size, max_txsize_lookup[ss_size_lookup[m_mi_size][h.subsampling_x][h.subsampling_y]]);
        int const step = 1 << tx_size;
        int const plane_size = ss_size_lookup[bsize][sub_x][sub_y];
        int const num4x4w = num_4x4_blocks_wide_lookup[plane_size];
        int const num4x4h = num_4x4_blocks_high_lookup[plane_size];
        int const base_x = (m_mi_col * 8) >> sub_x;
        int const base_y = (m_mi_row * 8) >> sub_y;
        if (m_is_inter) {
            if (m_mi_size < BLOCK_8X8) {
                for (int y = 0; y < num4x4h; ++y) {
                    for (int x = 0; x < num4x4w; ++x)
                        predict_inter(f, m_block, m_mi_row, m_mi_col, plane, base_x + 4 * x, base_y + 4 * y, 4, 4, y * num4x4w + x);
                }
            } else {
                predict_inter(f, m_block, m_mi_row, m_mi_col, plane, base_x, base_y, num4x4w * 4, num4x4h * 4, 0);
            }
        }
        int const max_x = (f.mi_cols * 8) >> sub_x;
        int const max_y = (f.mi_rows * 8) >> sub_y;
        int block_index = 0;
        std::uint8_t* above_nonzero = f.above_nonzero[plane];
        std::uint8_t* left_nonzero = m_left_nonzero[plane];
        for (int y = 0; y < num4x4h; y += step) {
            for (int x = 0; x < num4x4w; x += step) {
                int const start_x = base_x + 4 * x;
                int const start_y = base_y + 4 * y;
                std::uint8_t nonzero = 0;
                if (start_x < max_x && start_y < max_y) {
                    int const mode = plane > 0 ? m_uv_mode : (m_mi_size >= BLOCK_8X8 ? m_block.y_mode : m_block.sub_modes[block_index]);
                    if (!m_is_inter)
                        predict_intra(f, plane, start_x, start_y, m_avail_l || x > 0, m_avail_u || y > 0, x + step < num4x4w, tx_size, mode);
                    if (!m_block.skip) {
                        int tx_type = DCT_DCT;
                        if (plane == 0 && tx_size != TX_32X32 && !m_is_inter && !(tx_size == TX_4X4 && h.lossless))
                            tx_type = mode2txfm_map[mode];
                        int const eob = tokens(plane, start_x, start_y, tx_size, tx_type);
                        nonzero = eob > 0;
                        m_eob_total += nonzero;
                        if (eob > 0)
                            reconstruct(f, plane, start_x, start_y, tx_size, tx_type, h.lossless, m_coefs, eob);
                    }
                }
                for (int i = 0; i < step; ++i) {
                    above_nonzero[(start_x >> 2) + i] = nonzero;
                    left_nonzero[((start_y >> 2) + i) & 15] = nonzero;
                }
                block_index++;
            }
        }
        (void)segment;
    }
}

int TileDecoder::tokens(int plane, int start_x, int start_y, int tx_size, int tx_type)
{
    Vp9FrameHeader const& h = *f.header;
    int const seg_eob = 16 << (tx_size << 1);
    ScanOrder const& order = scan_order(tx_size, tx_type);
    std::uint8_t const* bands = tx_size == TX_4X4 ? coefband_4x4 : coefband_8x8plus;
    int const ref_type = m_is_inter;
    int const plane_type = plane > 0;
    auto const& probs = f.probs->coef[tx_size][plane_type][ref_type];
    auto& token_counts = counts.token[tx_size][plane_type][ref_type];
    auto& more_counts = counts.more_coefs[tx_size][plane_type][ref_type];
    std::int32_t const dc_q = f.dequant[m_block.segment_id][plane_type][0];
    std::int32_t const ac_q = f.dequant[m_block.segment_id][plane_type][1];
    int const dq_shift = tx_size == TX_32X32 ? 1 : 0;
    int const bit_depth = h.bit_depth;

    // The context of the first coefficient: whether the neighbours above
    // and to the left had any.
    int ctx;
    {
        int const sx = plane > 0 ? h.subsampling_x : 0;
        int const sy = plane > 0 ? h.subsampling_y : 0;
        int const max_x4 = (2 * f.mi_cols) >> sx;
        int const max_y4 = (2 * f.mi_rows) >> sy;
        int const numpts = 1 << tx_size;
        int const x4 = start_x >> 2;
        int const y4 = start_y >> 2;
        int above = 0;
        int left = 0;
        std::uint8_t const* above_nonzero = f.above_nonzero[plane];
        for (int i = 0; i < numpts; ++i) {
            if (x4 + i < max_x4)
                above |= above_nonzero[x4 + i];
            if (y4 + i < max_y4)
                left |= m_left_nonzero[plane][(y4 + i) & 15];
        }
        ctx = above + left;
    }

    int c = 0;
    bool check_eob = true;
    for (; c < seg_eob; ++c) {
        int const pos = order.scan[c];
        int const band = bands[c];
        if (c > 0)
            ctx = (1 + m_token_cache[order.neighbors[c][0]] + m_token_cache[order.neighbors[c][1]]) >> 1;
        std::uint8_t const* p = probs[band][ctx];
        if (check_eob) {
            bool const more = m_bool.read(p[0]);
            more_counts[band][ctx][more]++;
            if (!more)
                break;
        }
        if (!m_bool.read(p[1])) {
            token_counts[band][ctx][0]++;
            m_token_cache[pos] = 0;
            check_eob = false;
            continue;
        }
        check_eob = true;
        int token;
        if (!m_bool.read(p[2])) {
            token_counts[band][ctx][1]++;
            token = 1;
        } else {
            token_counts[band][ctx][2]++;
            std::uint8_t const* pareto = pareto_full[p[2]];
            int n = 4;
            do
                n = trees::token[n + m_bool.read(pareto[(n >> 1) - 2])];
            while (n > 0);
            token = -n;
        }
        m_token_cache[pos] = energy_class[token];
        // read_coef
        int coef;
        if (token < 5) {
            coef = token;
        } else {
            int const cat = extra_bits[token][0];
            int const num_extra = extra_bits[token][1];
            coef = extra_bits[token][2];
            if (token == 10) {
                for (int e = 0; e < bit_depth - 8; ++e)
                    coef += m_bool.read(255) << (5 + bit_depth - e);
            }
            for (int e = 0; e < num_extra; ++e)
                coef += m_bool.read(cat_probs[cat][e]) << (num_extra - 1 - e);
        }
        bool const sign = m_bool.read(128);
        std::int64_t const value = (static_cast<std::int64_t>(coef) * (c == 0 ? dc_q : ac_q)) >> dq_shift;
        m_coefs[pos] = static_cast<std::int32_t>(sign ? -value : value);
    }
    return c;
}

}
