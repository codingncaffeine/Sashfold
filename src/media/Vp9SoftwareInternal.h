#pragma once

// VP9 decoded on the processor, as the VP9 Bitstream & Decoding Process
// Specification (v0.7) describes it: what the decoder's stages share.
// Vp9Software.cpp reads a frame's compressed header, hands its tiles out
// (Vp9SoftwareTile.cpp: partitions, modes, motion vectors, coefficients),
// which predict and reconstruct as they go (Vp9SoftwareRecon.cpp), then
// filters the frame (Vp9SoftwareLoopFilter.cpp), adapts the probabilities
// to what it read and files the picture in the reference slots. Names
// follow the specification's where they stand for one of its variables.
//
// Samples are 8-bit (profiles 0 and 1) or 16-bit holding 10 or 12 (profiles
// 2 and 3); the prediction and reconstruction code is written once for both.

#include "media/Vp9.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace sashfold::media::vp9 {

constexpr int BLOCK_4X4 = 0;
constexpr int BLOCK_4X8 = 1;
constexpr int BLOCK_8X4 = 2;
constexpr int BLOCK_8X8 = 3;
constexpr int BLOCK_8X16 = 4;
constexpr int BLOCK_16X8 = 5;
constexpr int BLOCK_16X16 = 6;
constexpr int BLOCK_16X32 = 7;
constexpr int BLOCK_32X16 = 8;
constexpr int BLOCK_32X32 = 9;
constexpr int BLOCK_32X64 = 10;
constexpr int BLOCK_64X32 = 11;
constexpr int BLOCK_64X64 = 12;
constexpr int BLOCK_INVALID = 14;
constexpr int TX_4X4 = 0;
constexpr int TX_8X8 = 1;
constexpr int TX_16X16 = 2;
constexpr int TX_32X32 = 3;
constexpr int ONLY_4X4 = 0;
constexpr int ALLOW_8X8 = 1;
constexpr int ALLOW_16X16 = 2;
constexpr int ALLOW_32X32 = 3;
constexpr int TX_MODE_SELECT = 4;
constexpr int DCT_DCT = 0;
constexpr int ADST_DCT = 1;
constexpr int DCT_ADST = 2;
constexpr int ADST_ADST = 3;
constexpr int DC_PRED = 0;
constexpr int V_PRED = 1;
constexpr int H_PRED = 2;
constexpr int D45_PRED = 3;
constexpr int D135_PRED = 4;
constexpr int D117_PRED = 5;
constexpr int D153_PRED = 6;
constexpr int D207_PRED = 7;
constexpr int D63_PRED = 8;
constexpr int TM_PRED = 9;
constexpr int NEARESTMV = 10;
constexpr int NEARMV = 11;
constexpr int ZEROMV = 12;
constexpr int NEWMV = 13;
constexpr int NONE = -1;
constexpr int INTRA_FRAME = 0;
constexpr int LAST_FRAME = 1;
constexpr int GOLDEN_FRAME = 2;
constexpr int ALTREF_FRAME = 3;
constexpr int SINGLE_REFERENCE = 0;
constexpr int COMPOUND_REFERENCE = 1;
constexpr int REFERENCE_MODE_SELECT = 2;
constexpr int PARTITION_NONE = 0;
constexpr int PARTITION_HORZ = 1;
constexpr int PARTITION_VERT = 2;
constexpr int PARTITION_SPLIT = 3;
constexpr int SEG_LVL_ALT_Q = 0;
constexpr int SEG_LVL_ALT_L = 1;
constexpr int SEG_LVL_REF_FRAME = 2;
constexpr int SEG_LVL_SKIP = 3;
constexpr int switchable_filter = 4;

struct Mv {
    std::int16_t row = 0;
    std::int16_t col = 0;
    bool operator==(Mv const&) const = default;
};

// The probabilities a frame decodes with (the specification's probability
// tables, saved and loaded by frame context).
struct Probabilities {
    std::uint8_t tx[4][2][3]; // by the largest size allowed, then context: tx_probs_8x8, _16x16, _32x32
    std::uint8_t coef[4][2][2][6][6][3];
    std::uint8_t skip[3];
    std::uint8_t inter_mode[7][3];
    std::uint8_t interp_filter[4][2];
    std::uint8_t is_inter[4];
    std::uint8_t comp_mode[5];
    std::uint8_t single_ref[5][2];
    std::uint8_t comp_ref[5];
    std::uint8_t y_mode[4][9];
    std::uint8_t uv_mode[10][9];
    std::uint8_t partition[16][3];
    std::uint8_t mv_joint[3];
    std::uint8_t mv_sign[2];
    std::uint8_t mv_class[2][10];
    std::uint8_t mv_class0_bit[2];
    std::uint8_t mv_bits[2][10];
    std::uint8_t mv_class0_fr[2][2][3];
    std::uint8_t mv_fr[2][3];
    std::uint8_t mv_class0_hp[2];
    std::uint8_t mv_hp[2];

    static Probabilities defaults();
};

// How many times each value of each element was read (section 8.3), for
// the adaptation at the frame's end.
struct Counts {
    std::uint32_t intra_mode[4][10];
    std::uint32_t uv_mode[10][10];
    std::uint32_t partition[16][4];
    std::uint32_t interp_filter[4][3];
    std::uint32_t inter_mode[7][4];
    std::uint32_t tx[4][2][4];
    std::uint32_t is_inter[4][2];
    std::uint32_t comp_mode[5][2];
    std::uint32_t single_ref[5][2][2];
    std::uint32_t comp_ref[5][2];
    std::uint32_t skip[3][2];
    std::uint32_t mv_joint[4];
    std::uint32_t mv_sign[2][2];
    std::uint32_t mv_class[2][11];
    std::uint32_t mv_class0_bit[2][2];
    std::uint32_t mv_class0_fr[2][2][4];
    std::uint32_t mv_class0_hp[2][2];
    std::uint32_t mv_bits[2][10][2];
    std::uint32_t mv_fr[2][4];
    std::uint32_t mv_hp[2][2];
    std::uint32_t token[4][2][2][6][6][3];
    std::uint32_t more_coefs[4][2][2][6][6][2];

    void add(Counts const&);
};

// The arithmetic decoder (section 9.2): a window of up to 64 bits whose top
// eight are BoolValue, `bits` more behind them; past the data it reads
// zeros, as BoolMaxBits running out does.
class BoolDecoder {
public:
    // False when there is no byte to start from, or the marker bit is set.
    bool init(std::span<std::uint8_t const> data);
    bool read(int probability)
    {
        if (m_bits < 0)
            fill();
        unsigned const split = (m_range * static_cast<unsigned>(probability) + (256 - static_cast<unsigned>(probability))) >> 8;
        std::uint64_t const big_split = static_cast<std::uint64_t>(split) << 56;
        bool bit;
        if (m_value >= big_split) {
            m_range -= split;
            m_value -= big_split;
            bit = true;
        } else {
            m_range = split;
            bit = false;
        }
        int const shift = __builtin_clz(m_range) - 24;
        m_range <<= shift;
        m_value <<= shift;
        m_bits -= shift;
        return bit;
    }
    int literal(int n)
    {
        int x = 0;
        for (int i = 0; i < n; ++i)
            x = 2 * x + read(128);
        return x;
    }
    // Reads a value by its tree (section 9.3.3), the probability of each
    // node given by `probability(node)`.
    template<typename Probability>
    int tree(std::int8_t const* tree, Probability const& probability)
    {
        int n = 0;
        do
            n = tree[n + read(probability(n >> 1))];
        while (n > 0);
        return -n;
    }
    int tree(std::int8_t const* tree, std::uint8_t const* probs)
    {
        return this->tree(tree, [probs](int node) { return probs[node]; });
    }

private:
    void fill();
    std::uint8_t const* m_at = nullptr;
    std::uint8_t const* m_end = nullptr;
    std::uint64_t m_value = 0;
    int m_bits = -8;
    unsigned m_range = 255;
};

// The trees of section 9.3.1.
namespace trees {
extern std::int8_t const partition[6];
extern std::int8_t const cols_partition[2];
extern std::int8_t const rows_partition[2];
extern std::int8_t const intra_mode[18];
extern std::int8_t const segment[14];
extern std::int8_t const tx_size_32[6];
extern std::int8_t const tx_size_16[4];
extern std::int8_t const tx_size_8[2];
extern std::int8_t const inter_mode[6];
extern std::int8_t const interp_filter[4];
extern std::int8_t const mv_joint[6];
extern std::int8_t const mv_class[20];
extern std::int8_t const mv_fr[6];
extern std::int8_t const token[20];
}

// A decoded picture: three planes, each allocated to whole superblocks
// beyond the frame's own size (the decoding writes whole blocks), samples
// one byte each at 8 bits and two above.
struct Picture {
    int width = 0;
    int height = 0;
    int subsampling_x = 1;
    int subsampling_y = 1;
    int bit_depth = 8;
    int color_space = 0;
    bool color_range = false;
    struct Plane {
        int width = 0; // the samples that are the picture's
        int height = 0;
        int stride = 0; // samples a row, allocated
        int rows = 0; // rows allocated
        std::size_t offset = 0; // in samples
    };
    std::array<Plane, 3> planes {};
    std::vector<std::uint8_t> bytes;

    void allocate(int width, int height, int subsampling_x, int subsampling_y, int bit_depth);
    template<typename Pixel>
    Pixel* plane(int i)
    {
        return reinterpret_cast<Pixel*>(bytes.data()) + planes[static_cast<std::size_t>(i)].offset;
    }
    template<typename Pixel>
    Pixel const* plane(int i) const
    {
        return reinterpret_cast<Pixel const*>(bytes.data()) + planes[static_cast<std::size_t>(i)].offset;
    }
};

// What each 8x8 block of the frame was decoded with (the specification's
// per-position arrays: MiSizes, Skips, TxSizes, YModes, SegmentIds,
// RefFrames, InterpFilters, Mvs, SubMvs, SubModes), filled for every 8x8
// position a block covers.
struct ModeInfo {
    std::uint8_t size = 0;
    std::uint8_t skip = 0;
    std::uint8_t tx_size = 0;
    std::uint8_t y_mode = 0;
    std::uint8_t segment_id = 0;
    std::uint8_t interp_filter = 0;
    std::int8_t ref_frame[2] { INTRA_FRAME, NONE };
    std::uint8_t sub_modes[4] {};
    Mv mv[2][4] {}; // SubMvs; [list][3] is the block's (Mvs)
};

// The previous frame's motion, for the prediction of the next (PrevMvs,
// PrevRefFrames).
struct PrevMotion {
    std::int8_t ref_frame[2] { INTRA_FRAME, NONE };
    Mv mv[2] {};
};

// A reference as an inter block reads it: the picture and how it scales
// to the frame being decoded (section 8.5.2.3).
struct Reference {
    Picture const* picture = nullptr;
    bool valid = true; // of a size the frame may scale from
    int x_scale = 1 << 14;
    int y_scale = 1 << 14;
    int x_step = 16;
    int y_step = 16;
    bool scaled() const { return x_scale != (1 << 14) || y_scale != (1 << 14); }
};

// Everything about the frame being decoded that its tiles read.
struct FrameState {
    Vp9FrameHeader const* header = nullptr;
    int mi_cols = 0;
    int mi_rows = 0;
    int sb64_cols = 0;
    int sb64_rows = 0;
    int tx_mode = 0;
    int reference_mode = SINGLE_REFERENCE;
    int comp_fixed_ref = ALTREF_FRAME;
    int comp_var_ref[2] { LAST_FRAME, GOLDEN_FRAME };
    bool use_prev_frame_mvs = false;
    bool high_bit_depth = false;
    Probabilities const* probs = nullptr;
    Picture* picture = nullptr;
    std::array<Reference, 3> references {}; // by ref_frame - LAST_FRAME
    // Per segment: the quantizer steps, [plane > 0][ac], and the loop
    // filter level by reference and mode (LvlLookup).
    std::int32_t dequant[8][2][2] {};
    std::uint8_t filter_levels[8][4][2] {};
    // The mode info of every 8x8 position, the segment map being written
    // and the one before, the previous frame's motion.
    ModeInfo* modes = nullptr;
    std::uint8_t* segment_ids = nullptr;
    std::uint8_t const* prev_segment_ids = nullptr;
    PrevMotion const* prev_motion = nullptr;
    // The above contexts, shared by the tiles (each reads and writes only
    // its own columns).
    std::uint8_t* above_nonzero[3] {};
    std::uint8_t* above_partition = nullptr;
    std::uint8_t* above_seg_pred = nullptr;

    ModeInfo& mode_at(int row, int col) const { return modes[static_cast<std::size_t>(row) * static_cast<std::size_t>(mi_cols) + static_cast<std::size_t>(col)]; }
};

// One tile column's decoding: its arithmetic decoder, left contexts, the
// counts it gathers and the current block's variables.
class TileDecoder {
public:
    explicit TileDecoder(FrameState const& frame);
    // Told the superblock rows of the frame done so far, after each.
    std::function<void(int)> on_row;
    // Decodes the tile with these bounds (in 8x8 units) from its bytes.
    bool decode(std::span<std::uint8_t const> data, int mi_row_start, int mi_row_end, int mi_col_start, int mi_col_end);
    Counts counts {};

private:
    void decode_partition(int r, int c, int bsize);
    void decode_block(int r, int c, int subsize);
    void intra_frame_mode_info();
    void inter_frame_mode_info();
    void intra_segment_id();
    void inter_segment_id();
    void read_skip();
    void read_tx_size(bool allow_select);
    void read_is_inter();
    void intra_block_mode_info();
    void inter_block_mode_info();
    void read_ref_frames();
    void assign_mv(bool compound);
    void read_mv(int ref);
    int read_mv_component(int comp, bool use_hp);
    bool seg_feature_active(int feature) const;
    int get_segment_id() const;

    void find_mv_refs(int ref_frame, int block);
    void find_best_ref_mvs(int ref_list);
    void append_sub8x8_mvs(int block, int ref_list);
    void add_mv_ref_list(Mv mv);
    void if_diff_ref_frame_add_mv(std::int8_t const* frames, Mv const* mvs, int ref_frame);

    void residual();
    int tokens(int plane, int start_x, int start_y, int tx_size, int tx_type);

    FrameState const& f;
    BoolDecoder m_bool;
    bool m_corrupt = false; // a block the stream may not hold: the tile stops
    int m_mi_col_start = 0;
    int m_mi_col_end = 0;

    // Left contexts, by position within the superblock row.
    std::uint8_t m_left_nonzero[3][16] {};
    std::uint8_t m_left_partition[8] {};
    std::uint8_t m_left_seg_pred[8] {};

    // The block being decoded.
    int m_mi_row = 0;
    int m_mi_col = 0;
    int m_mi_size = 0;
    bool m_avail_u = false;
    bool m_avail_l = false;
    ModeInfo m_block;
    ModeInfo const* m_above = nullptr; // the mode info above and left, when available
    ModeInfo const* m_left = nullptr;
    bool m_is_inter = false;
    int m_uv_mode = 0;
    bool m_left_intra = true, m_above_intra = true, m_left_single = true, m_above_single = true;
    int m_left_ref[2] { INTRA_FRAME, NONE };
    int m_above_ref[2] { INTRA_FRAME, NONE };
    int m_eob_total = 0;

    // Motion vector prediction.
    Mv m_ref_list_mv[2] {};
    int m_ref_mv_count = 0;
    Mv m_nearest_mv[2] {}, m_near_mv[2] {}, m_best_mv[2] {};
    Mv m_mv[2] {};
    int m_mode_context[4] {};

    // The coefficients of the transform block being read, dequantized,
    // in raster order; which are set; the token energies by position.
    alignas(32) std::int32_t m_coefs[1024] {};
    std::uint8_t m_token_cache[1024] {};
};

// Prediction and reconstruction (Vp9SoftwareRecon.cpp).
// Intra prediction of one transform block (section 8.5.1).
void predict_intra(FrameState const& f, int plane, int x, int y, bool have_left, bool have_above, bool not_on_right, int tx_size, int mode);
// Inter prediction of a w x h region of a plane (section 8.5.2), from the
// block's references and motion vectors.
void predict_inter(FrameState const& f, ModeInfo const& block, int mi_row, int mi_col, int plane, int x, int y, int w, int h, int block_index);
// Adds the inverse transform of `coefs` (raster order, `eob` read in scan
// order) to the prediction at (x, y) (section 8.6.2), and clears the
// coefficients it used.
void reconstruct(FrameState const& f, int plane, int x, int y, int tx_size, int tx_type, bool lossless, std::int32_t* coefs, int eob);

// The loop filter (section 8.8) of one superblock: its planes' vertical
// edges, then their horizontal ones. In the specification's raster order a
// superblock comes after the one to its left and the row above; it reads
// and changes samples of those two and of the one above and to the right,
// so a row may run two superblocks behind the row above it.
void loop_filter_superblock(FrameState const& f, int sb_row, int sb_col);

// The probabilities of a token's nodes past the second (the Pareto model,
// section 9.3.2), by the second's probability.
extern std::uint8_t pareto_full[256][8];
// The neighbours each coefficient's context reads (section 9.3.2), by
// transform size and type, in scan order.
struct ScanOrder {
    std::int16_t const* scan;
    std::int16_t const (*neighbors)[2];
};
ScanOrder const& scan_order(int tx_size, int tx_type);
void init_tables();

}
