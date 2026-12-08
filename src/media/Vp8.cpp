#include "media/Vp8.h"

#include "media/Vp8Data.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <vector>

// VP8 as RFC 6386 describes it: the frame header (section 9), the modes and
// motion vectors of each macroblock (11, 16, 17), the coefficient tokens
// (13), intra and inter prediction (12, 18), the inverse transforms (14)
// and the loop filter (15). Where the prose and the reference decoder of
// section 20 differ, the reference decoder is followed, as the RFC says it
// must be: a NEWMV vector is not clamped after its offset is added; a
// block's "has coefficients" context is whether any token but the first
// end-of-block was read.

namespace sashfold::media {

using namespace vp8data;

namespace {

// The arithmetic decoder (section 7): the same as VP9's, without a marker
// bit; past the data it reads zeros.
class BoolDecoder {
public:
    void init(std::span<std::uint8_t const> data)
    {
        m_at = data.data();
        m_end = data.data() + data.size();
        m_value = 0;
        m_bits = -8;
        m_range = 255;
        fill();
    }
    int read(int probability)
    {
        if (m_bits < 0)
            fill();
        unsigned const split = (m_range * static_cast<unsigned>(probability) + (256 - static_cast<unsigned>(probability))) >> 8;
        std::uint64_t const big_split = static_cast<std::uint64_t>(split) << 56;
        int bit;
        if (m_value >= big_split) {
            m_range -= split;
            m_value -= big_split;
            bit = 1;
        } else {
            m_range = split;
            bit = 0;
        }
        int const shift = __builtin_clz(m_range) - 24;
        m_range <<= shift;
        m_value <<= shift;
        m_bits -= shift;
        return bit;
    }
    int literal(int n)
    {
        int v = 0;
        while (n--)
            v = (v << 1) | read(128);
        return v;
    }
    int signed_literal(int n)
    {
        int const v = literal(n);
        return read(128) ? -v : v;
    }
    int tree(std::int8_t const* tree, std::uint8_t const* probs)
    {
        int n = 0;
        do
            n = tree[n + read(probs[n >> 1])];
        while (n > 0);
        return -n;
    }

private:
    void fill()
    {
        int shift = 48 - m_bits;
        while (shift >= 0) {
            if (m_at == m_end) {
                m_bits = 0x4000;
                return;
            }
            m_value |= static_cast<std::uint64_t>(*m_at++) << shift;
            m_bits += 8;
            shift -= 8;
        }
    }
    std::uint8_t const* m_at = nullptr;
    std::uint8_t const* m_end = nullptr;
    std::uint64_t m_value = 0;
    int m_bits = -8;
    unsigned m_range = 255;
};

// Modes (sections 11, 16).
enum : int { DC_PRED = 0, V_PRED, H_PRED, TM_PRED, B_PRED, NEARESTMV, NEARMV, ZEROMV, NEWMV, SPLITMV };
enum : int { B_DC_PRED = 0, B_TM_PRED, B_VE_PRED, B_HE_PRED, B_LD_PRED, B_RD_PRED, B_VR_PRED, B_VL_PRED, B_HD_PRED, B_HU_PRED };
enum : int { INTRA_FRAME = 0, LAST_FRAME, GOLDEN_FRAME, ALTREF_FRAME };

std::int8_t const kf_ymode_tree[8] = { -B_PRED, 2, 4, 6, -DC_PRED, -V_PRED, -H_PRED, -TM_PRED };
std::int8_t const ymode_tree[8] = { -DC_PRED, 2, 4, 6, -V_PRED, -H_PRED, -TM_PRED, -B_PRED };
std::int8_t const uv_mode_tree[6] = { -DC_PRED, 2, -V_PRED, 4, -H_PRED, -TM_PRED };
std::int8_t const bmode_tree[18] = { -B_DC_PRED, 2, -B_TM_PRED, 4, -B_VE_PRED, 6, 8, 12, -B_HE_PRED, 10, -B_RD_PRED, -B_VR_PRED, -B_LD_PRED, 14,
    -B_VL_PRED, 16, -B_HD_PRED, -B_HU_PRED };
std::int8_t const segment_tree[6] = { 2, 4, -0, -1, -2, -3 };
std::int8_t const mv_ref_tree[8] = { -ZEROMV, 2, -NEARESTMV, 4, -NEARMV, 6, -NEWMV, -SPLITMV };
enum : int { SPLIT_TOP_BOTTOM = 0, SPLIT_LEFT_RIGHT, SPLIT_QUARTERS, SPLIT_16 };
std::int8_t const mvpartition_tree[6] = { -SPLIT_16, 2, -SPLIT_QUARTERS, 4, -SPLIT_TOP_BOTTOM, -SPLIT_LEFT_RIGHT };
std::uint8_t const mvpartition_probs[3] = { 110, 111, 150 };
enum : int { LEFT4X4 = 0, ABOVE4X4, ZERO4X4, NEW4X4 };
std::int8_t const sub_mv_ref_tree[6] = { -LEFT4X4, 2, -ABOVE4X4, 4, -ZERO4X4, -NEW4X4 };
std::int8_t const small_mvtree[14] = { 2, 8, 4, 6, -0, -1, -2, -3, 10, 12, -4, -5, -6, -7 };
std::uint8_t const kf_ymode_probs[4] = { 145, 156, 163, 128 };
std::uint8_t const kf_uv_mode_probs[3] = { 142, 114, 183 };
std::uint8_t const default_ymode_probs[4] = { 112, 86, 140, 37 };
std::uint8_t const default_uv_mode_probs[3] = { 162, 101, 204 };
// Which partition each subblock belongs to, by split (section 16.4).
std::uint8_t const mbsplits[4][16] = {
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1 },
    { 0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3 },
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
};
int const mbsplit_count[4] = { 2, 2, 4, 16 };

// Coefficients (section 13).
std::uint8_t const coeff_bands[17] = { 0, 1, 2, 3, 6, 4, 5, 6, 6, 6, 6, 6, 6, 6, 6, 7, 0 };
std::uint8_t const zigzag[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
std::uint8_t const pcat1[] = { 159, 0 };
std::uint8_t const pcat2[] = { 165, 145, 0 };
std::uint8_t const pcat3[] = { 173, 148, 140, 0 };
std::uint8_t const pcat4[] = { 176, 155, 140, 135, 0 };
std::uint8_t const pcat5[] = { 180, 157, 141, 134, 130, 0 };
std::uint8_t const pcat6[] = { 254, 254, 243, 230, 196, 177, 153, 140, 133, 130, 129, 0 };
std::uint8_t const* const pcats[6] = { pcat1, pcat2, pcat3, pcat4, pcat5, pcat6 };
int const cat_bases[6] = { 5, 7, 11, 19, 35, 67 };
enum : int { TYPE_Y_AFTER_Y2 = 0, TYPE_Y2, TYPE_UV, TYPE_Y_WITH_DC };

struct Mv {
    std::int16_t row = 0;
    std::int16_t col = 0;
    bool operator==(Mv const&) const = default;
    bool zero() const { return row == 0 && col == 0; }
};

// A decoded picture: three planes with a border around each for the
// out-of-frame samples intra prediction reads (section 12), the planes
// whole macroblocks in size.
constexpr int border = 32;
struct Frame {
    int mb_cols = 0;
    int mb_rows = 0;
    int stride[3] {};
    std::vector<std::uint8_t> planes[3];
    void allocate(int cols, int rows)
    {
        mb_cols = cols;
        mb_rows = rows;
        for (int p = 0; p < 3; ++p) {
            int const size = p == 0 ? 16 : 8;
            stride[p] = cols * size + 2 * border;
            planes[p].assign(static_cast<std::size_t>(stride[p]) * static_cast<std::size_t>(rows * size + 2 * border), 0);
        }
    }
    // The sample at (0, 0) of a plane.
    std::uint8_t* origin(int p) { return planes[p].data() + static_cast<std::ptrdiff_t>(border) * stride[p] + border; }
    std::uint8_t const* origin(int p) const { return planes[p].data() + static_cast<std::ptrdiff_t>(border) * stride[p] + border; }
};

// What each macroblock was decoded with; kept from frame to frame for the
// segment map.
struct MbInfo {
    std::uint8_t y_mode = DC_PRED;
    std::uint8_t uv_mode = DC_PRED;
    std::uint8_t ref_frame = INTRA_FRAME;
    std::uint8_t segment_id = 0;
    std::uint8_t skip = 0;
    bool has_data = false; // any coefficient token read (the loop filter's test)
    Mv mv;
    Mv mvs[16];
    std::uint8_t bmodes[16] {};
};

struct Entropy {
    std::uint8_t coeff[4][8][3][11];
    std::uint8_t mv[2][19];
    std::uint8_t ymode[4];
    std::uint8_t uv_mode[3];
};

Entropy default_entropy()
{
    Entropy e;
    std::memcpy(e.coeff, default_coeff_probs, sizeof e.coeff);
    std::memcpy(e.mv, default_mv_probs, sizeof e.mv);
    std::memcpy(e.ymode, default_ymode_probs, sizeof e.ymode);
    std::memcpy(e.uv_mode, default_uv_mode_probs, sizeof e.uv_mode);
    return e;
}

inline std::uint8_t clamp255(int v) { return static_cast<std::uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v)); }

}

std::optional<Vp8FrameTag> parse_vp8_frame_tag(std::span<std::uint8_t const> data)
{
    if (data.size() < 3)
        return std::nullopt;
    std::uint32_t const raw = data[0] | (data[1] << 8) | (static_cast<std::uint32_t>(data[2]) << 16);
    Vp8FrameTag tag;
    tag.key_frame = !(raw & 1);
    tag.version = (raw >> 1) & 7;
    tag.show_frame = (raw >> 4) & 1;
    tag.first_partition_size = (raw >> 5) & 0x7FFFF;
    if (tag.key_frame) {
        if (data.size() < 10 || data[3] != 0x9d || data[4] != 0x01 || data[5] != 0x2a)
            return std::nullopt;
        std::uint32_t const w = data[6] | (data[7] << 8);
        std::uint32_t const h = data[8] | (data[9] << 8);
        tag.width = static_cast<int>(w & 0x3FFF);
        tag.horizontal_scale = static_cast<int>(w >> 14);
        tag.height = static_cast<int>(h & 0x3FFF);
        tag.vertical_scale = static_cast<int>(h >> 14);
        if (tag.width == 0 || tag.height == 0)
            return std::nullopt;
    }
    return tag;
}

struct Vp8Decoder::Impl {
    long long max_pixels;
    int width = 0;
    int height = 0;
    int mb_cols = 0;
    int mb_rows = 0;
    int colour_space = 0;
    bool have_key_frame = false;
    bool last_shown = false;

    std::shared_ptr<Frame> refs[4]; // by reference: [0] is the frame being decoded
    std::vector<std::shared_ptr<Frame>> spare;
    std::shared_ptr<Frame> output;

    Entropy entropy = default_entropy();
    // Kept from frame to frame.
    bool segmentation_enabled = false;
    bool segment_abs = false;
    int segment_quant[4] {};
    int segment_lf[4] {};
    std::uint8_t segment_probs[3] { 255, 255, 255 };
    bool lf_delta_enabled = false;
    int ref_lf_deltas[4] {};
    int mode_lf_deltas[4] {};
    std::vector<MbInfo> mb_info; // (mb_rows + 1) x (mb_cols + 1): a border row above and column left

    // This frame's header.
    Vp8FrameTag tag;
    bool update_segment_map = false;
    int partitions = 1;
    bool simple_filter = false;
    int filter_level = 0;
    int sharpness = 0;
    bool refresh_entropy = true;
    bool refresh_golden = false;
    bool refresh_altref = false;
    bool refresh_last = true;
    int copy_to_golden = 0;
    int copy_to_altref = 0;
    bool sign_bias[4] {};
    bool skip_enabled = false;
    int prob_skip = 0;
    int prob_intra = 0;
    int prob_last = 0;
    int prob_golden = 0;
    // Dequantization factors by segment: [Y1, Y2, UV][DC, AC].
    int dequant[4][3][2] {};

    // Contexts.
    std::vector<std::array<std::uint8_t, 9>> above_nonzero; // per column: 4 Y, 2 U, 2 V, Y2
    std::array<std::uint8_t, 9> left_nonzero {};
    std::vector<std::uint8_t> above_bmodes; // per 4x4 column, key frames
    std::uint8_t left_bmodes[4] {};

    MbInfo& info(int row, int col) { return mb_info[static_cast<std::size_t>(row + 1) * static_cast<std::size_t>(mb_cols + 1) + static_cast<std::size_t>(col + 1)]; }

    bool decode(std::span<std::uint8_t const> data);
    bool read_header(BoolDecoder& bd);
    void read_kf_modes(BoolDecoder& bd, MbInfo& mb, int col);
    void read_inter_modes(BoolDecoder& bd, MbInfo& mb, int row, int col);
    Mv read_mv(BoolDecoder& bd);
    int read_mv_component(BoolDecoder& bd, std::uint8_t const* p);
    bool read_tokens(BoolDecoder& bd, MbInfo& mb, int col, std::int16_t (*coefs)[16]);
    void reconstruct(MbInfo& mb, int row, int col, std::int16_t (*coefs)[16], bool has_coefs);
    void predict_inter(MbInfo const& mb, int row, int col);
    void loop_filter();
};

Vp8Decoder::Vp8Decoder(long long max_pixels)
    : m(std::make_unique<Impl>())
{
    m->max_pixels = max_pixels;
}

Vp8Decoder::~Vp8Decoder() = default;

bool Vp8Decoder::decode(std::span<std::uint8_t const> frame) { return m->decode(frame); }
bool Vp8Decoder::shown() const { return m->last_shown; }
int Vp8Decoder::color_space() const { return m->colour_space; }

void Vp8Decoder::reset()
{
    long long const max = m->max_pixels;
    m = std::make_unique<Impl>();
    m->max_pixels = max;
}

std::optional<Nv12Picture> Vp8Decoder::picture() const
{
    if (!m->output)
        return std::nullopt;
    Frame const& f = *m->output;
    Nv12Picture out;
    out.width = m->width;
    out.height = m->height;
    out.luma.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height));
    for (int y = 0; y < out.height; ++y)
        std::memcpy(out.luma.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(out.width), f.origin(0) + static_cast<std::ptrdiff_t>(y) * f.stride[0],
            static_cast<std::size_t>(out.width));
    int const cw = out.chroma_width();
    int const ch = out.chroma_height();
    out.chroma.resize(static_cast<std::size_t>(cw) * 2 * static_cast<std::size_t>(ch));
    for (int y = 0; y < ch; ++y) {
        std::uint8_t const* u = f.origin(1) + static_cast<std::ptrdiff_t>(y) * f.stride[1];
        std::uint8_t const* v = f.origin(2) + static_cast<std::ptrdiff_t>(y) * f.stride[2];
        std::uint8_t* to = out.chroma.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(cw) * 2;
        for (int x = 0; x < cw; ++x) {
            to[2 * x] = u[x];
            to[2 * x + 1] = v[x];
        }
    }
    return out;
}

bool Vp8Decoder::Impl::read_header(BoolDecoder& bd)
{
    bool const key = tag.key_frame;
    if (key) {
        colour_space = bd.literal(1);
        bd.literal(1); // clamping_type: the reconstruction always clamps
        // A key frame starts the carried state afresh.
        segment_abs = false;
        std::fill(std::begin(segment_quant), std::end(segment_quant), 0);
        std::fill(std::begin(segment_lf), std::end(segment_lf), 0);
        std::fill(std::begin(ref_lf_deltas), std::end(ref_lf_deltas), 0);
        std::fill(std::begin(mode_lf_deltas), std::end(mode_lf_deltas), 0);
    }
    segmentation_enabled = bd.literal(1);
    update_segment_map = false;
    if (segmentation_enabled) {
        update_segment_map = bd.literal(1);
        bool const update_data = bd.literal(1);
        if (update_data) {
            segment_abs = bd.literal(1);
            for (int& q : segment_quant)
                q = bd.literal(1) ? bd.signed_literal(7) : 0;
            for (int& lf : segment_lf)
                lf = bd.literal(1) ? bd.signed_literal(6) : 0;
        }
        if (update_segment_map) {
            for (std::uint8_t& p : segment_probs)
                p = static_cast<std::uint8_t>(bd.literal(1) ? bd.literal(8) : 255);
        }
    }
    simple_filter = bd.literal(1);
    filter_level = bd.literal(6);
    sharpness = bd.literal(3);
    lf_delta_enabled = bd.literal(1);
    if (lf_delta_enabled && bd.literal(1)) {
        for (int& d : ref_lf_deltas) {
            if (bd.literal(1))
                d = bd.signed_literal(6);
        }
        for (int& d : mode_lf_deltas) {
            if (bd.literal(1))
                d = bd.signed_literal(6);
        }
    }
    partitions = 1 << bd.literal(2);
    // quant_indices
    int const yac = bd.literal(7);
    auto const delta = [&bd] { return bd.literal(1) ? bd.signed_literal(4) : 0; };
    int const ydc_delta = delta();
    int const y2dc_delta = delta();
    int const y2ac_delta = delta();
    int const uvdc_delta = delta();
    int const uvac_delta = delta();
    for (int s = 0; s < 4; ++s) {
        int q = yac;
        if (segmentation_enabled)
            q = segment_abs ? segment_quant[s] : q + segment_quant[s];
        auto const dc = [](int index) { return static_cast<int>(dc_qlookup[std::clamp(index, 0, 127)]); };
        auto const ac = [](int index) { return static_cast<int>(ac_qlookup[std::clamp(index, 0, 127)]); };
        dequant[s][0][0] = dc(q + ydc_delta);
        dequant[s][0][1] = ac(q);
        dequant[s][1][0] = dc(q + y2dc_delta) * 2;
        dequant[s][1][1] = std::max(8, ac(q + y2ac_delta) * 155 / 100);
        dequant[s][2][0] = std::min(132, dc(q + uvdc_delta));
        dequant[s][2][1] = ac(q + uvac_delta);
    }
    if (key) {
        refresh_entropy = bd.literal(1);
        refresh_golden = refresh_altref = refresh_last = true;
        copy_to_golden = copy_to_altref = 0;
        sign_bias[GOLDEN_FRAME] = sign_bias[ALTREF_FRAME] = false;
    } else {
        refresh_golden = bd.literal(1);
        refresh_altref = bd.literal(1);
        copy_to_golden = refresh_golden ? 0 : bd.literal(2);
        copy_to_altref = refresh_altref ? 0 : bd.literal(2);
        sign_bias[GOLDEN_FRAME] = bd.literal(1);
        sign_bias[ALTREF_FRAME] = bd.literal(1);
        refresh_entropy = bd.literal(1);
        refresh_last = bd.literal(1);
    }
    return true;
}

// Modes of a key frame's macroblock (section 11).
void Vp8Decoder::Impl::read_kf_modes(BoolDecoder& bd, MbInfo& mb, int col)
{
    mb.ref_frame = INTRA_FRAME;
    mb.mv = Mv {};
    mb.y_mode = static_cast<std::uint8_t>(bd.tree(kf_ymode_tree, kf_ymode_probs));
    std::uint8_t* above = &above_bmodes[static_cast<std::size_t>(col) * 4];
    if (mb.y_mode == B_PRED) {
        for (int b = 0; b < 16; ++b) {
            int const a = b < 4 ? above[b] : mb.bmodes[b - 4];
            int const l = (b & 3) == 0 ? left_bmodes[b >> 2] : mb.bmodes[b - 1];
            mb.bmodes[b] = static_cast<std::uint8_t>(bd.tree(bmode_tree, kf_bmode_probs[a][l]));
        }
    } else {
        static constexpr std::uint8_t implied[4] = { B_DC_PRED, B_VE_PRED, B_HE_PRED, B_TM_PRED };
        std::fill(std::begin(mb.bmodes), std::end(mb.bmodes), implied[mb.y_mode]);
    }
    for (int i = 0; i < 4; ++i) {
        above[i] = mb.bmodes[12 + i];
        left_bmodes[i] = mb.bmodes[i * 4 + 3];
    }
    mb.uv_mode = static_cast<std::uint8_t>(bd.tree(uv_mode_tree, kf_uv_mode_probs));
}

int Vp8Decoder::Impl::read_mv_component(BoolDecoder& bd, std::uint8_t const* p)
{
    enum { IS_SHORT = 0, SIGN = 1, SHORT = 2, BITS = 9 };
    int a = 0;
    if (bd.read(p[IS_SHORT])) {
        for (int i = 0; i < 3; ++i)
            a += bd.read(p[BITS + i]) << i;
        for (int i = 9; i > 3; --i)
            a += bd.read(p[BITS + i]) << i;
        if (!(a & 0xFFF0) || bd.read(p[BITS + 3]))
            a += 8;
    } else {
        a = bd.tree(small_mvtree, p + SHORT);
    }
    return (a && bd.read(p[SIGN])) ? -a : a;
}

// A motion vector as stored: quarter-sample units doubled (eighths).
Mv Vp8Decoder::Impl::read_mv(BoolDecoder& bd)
{
    Mv v;
    v.row = static_cast<std::int16_t>(read_mv_component(bd, entropy.mv[0]) * 2);
    v.col = static_cast<std::int16_t>(read_mv_component(bd, entropy.mv[1]) * 2);
    return v;
}


// Modes and motion vectors of an inter frame's macroblock (sections 16, 17).
void Vp8Decoder::Impl::read_inter_modes(BoolDecoder& bd, MbInfo& mb, int row, int col)
{
    if (!bd.read(prob_intra)) {
        // An intra macroblock: no motion, the frame's mode probabilities.
        mb.ref_frame = INTRA_FRAME;
        mb.mv = Mv {};
        std::fill(std::begin(mb.mvs), std::end(mb.mvs), Mv {});
        mb.y_mode = static_cast<std::uint8_t>(bd.tree(ymode_tree, entropy.ymode));
        if (mb.y_mode == B_PRED) {
            for (std::uint8_t& b : mb.bmodes)
                b = static_cast<std::uint8_t>(bd.tree(bmode_tree, bmode_probs));
        }
        mb.uv_mode = static_cast<std::uint8_t>(bd.tree(uv_mode_tree, entropy.uv_mode));
        return;
    }
    mb.ref_frame = bd.read(prob_last) ? (bd.read(prob_golden) ? ALTREF_FRAME : GOLDEN_FRAME) : LAST_FRAME;
    mb.uv_mode = DC_PRED;

    // vp8_find_near_mvs (16.3): the above, left and above-left
    // macroblocks' vectors, weighted 2, 2 and 1.
    MbInfo const& above = info(row - 1, col);
    MbInfo const& left = info(row, col - 1);
    MbInfo const& above_left = info(row - 1, col - 1);
    Mv near_mvs[4] {};
    int cnt[4] {};
    int index = 0;
    auto const biased = [this, &mb](MbInfo const& x) {
        Mv v = x.mv;
        if (sign_bias[x.ref_frame] != sign_bias[mb.ref_frame]) {
            v.row = static_cast<std::int16_t>(-v.row);
            v.col = static_cast<std::int16_t>(-v.col);
        }
        return v;
    };
    if (above.ref_frame != INTRA_FRAME) {
        if (!above.mv.zero()) {
            near_mvs[++index] = biased(above);
            cnt[index] += 2;
        } else {
            cnt[0] += 2;
        }
    }
    if (left.ref_frame != INTRA_FRAME) {
        if (!left.mv.zero()) {
            Mv const v = biased(left);
            if (!(v == near_mvs[index]))
                near_mvs[++index] = v;
            cnt[index] += 2;
        } else {
            cnt[0] += 2;
        }
    }
    if (above_left.ref_frame != INTRA_FRAME) {
        if (!above_left.mv.zero()) {
            Mv const v = biased(above_left);
            if (!(v == near_mvs[index]))
                near_mvs[++index] = v;
            cnt[index] += 1;
        } else {
            cnt[0] += 1;
        }
    }
    if (cnt[3] && near_mvs[index] == near_mvs[1])
        cnt[1] += 1;
    cnt[3] = (above.y_mode == SPLITMV) * 2 + (left.y_mode == SPLITMV) * 2 + (above_left.y_mode == SPLITMV);
    if (cnt[2] > cnt[1]) {
        std::swap(cnt[1], cnt[2]);
        std::swap(near_mvs[1], near_mvs[2]);
    }
    if (cnt[1] >= cnt[0])
        near_mvs[0] = near_mvs[1];
    // The bounds, eighth samples, a macroblock's border beyond the frame.
    int const to_left = -((col + 1) << 7);
    int const to_right = (mb_cols - col) << 7;
    int const to_top = -((row + 1) << 7);
    int const to_bottom = (mb_rows - row) << 7;
    auto const clamp = [&](Mv v) {
        return Mv { static_cast<std::int16_t>(std::clamp<int>(v.row, to_top, to_bottom)), static_cast<std::int16_t>(std::clamp<int>(v.col, to_left, to_right)) };
    };
    std::uint8_t probs[4];
    for (int i = 0; i < 4; ++i)
        probs[i] = mode_contexts[cnt[i]][i];
    mb.y_mode = static_cast<std::uint8_t>(bd.tree(mv_ref_tree, probs));
    Mv const best = clamp(near_mvs[0]);
    switch (mb.y_mode) {
    case NEARESTMV:
        mb.mv = clamp(near_mvs[1]);
        break;
    case NEARMV:
        mb.mv = clamp(near_mvs[2]);
        break;
    case ZEROMV:
        mb.mv = Mv {};
        break;
    case NEWMV: {
        Mv const d = read_mv(bd);
        mb.mv = Mv { static_cast<std::int16_t>(d.row + best.row), static_cast<std::int16_t>(d.col + best.col) };
        break;
    }
    default: { // SPLITMV (16.4)
        int const split = bd.tree(mvpartition_tree, mvpartition_probs);
        std::uint8_t const* layout = mbsplits[split];
        // A neighbour's subblock vector: its own when it was split,
        // its macroblock's otherwise (zero when intra or off the frame).
        auto const left_of = [&](int b) { return (b & 3) ? mb.mvs[b - 1] : (left.y_mode == SPLITMV ? left.mvs[b + 3] : left.mv); };
        auto const above_of = [&](int b) { return b >= 4 ? mb.mvs[b - 4] : (above.y_mode == SPLITMV ? above.mvs[b + 12] : above.mv); };
        for (int part = 0; part < mbsplit_count[split]; ++part) {
            int first = 0;
            while (layout[first] != part)
                first++;
            Mv const l = left_of(first);
            Mv const a = above_of(first);
            int context;
            if (l == a)
                context = l.zero() ? 4 : 3;
            else if (a.zero())
                context = 2;
            else if (l.zero())
                context = 1;
            else
                context = 0;
            Mv v;
            switch (bd.tree(sub_mv_ref_tree, sub_mv_ref_probs[context])) {
            case LEFT4X4:
                v = l;
                break;
            case ABOVE4X4:
                v = a;
                break;
            case ZERO4X4:
                v = Mv {};
                break;
            default: {
                Mv const d = read_mv(bd);
                v = Mv { static_cast<std::int16_t>(d.row + best.row), static_cast<std::int16_t>(d.col + best.col) };
                break;
            }
            }
            for (int b = 0; b < 16; ++b) {
                if (layout[b] == part)
                    mb.mvs[b] = v;
            }
        }
        mb.mv = mb.mvs[15];
        return;
    }
    }
    std::fill(std::begin(mb.mvs), std::end(mb.mvs), mb.mv);
}

// The coefficient tokens of a macroblock (section 13; tokens.c): 25
// blocks, Y2 last in `coefs`, dequantized, in raster order. True when any
// block has a coefficient token.
bool Vp8Decoder::Impl::read_tokens(BoolDecoder& bd, MbInfo& mb, int col, std::int16_t (*coefs)[16])
{
    std::array<std::uint8_t, 9>& above = above_nonzero[static_cast<std::size_t>(col)];
    bool const has_y2 = mb.y_mode != B_PRED && mb.y_mode != SPLITMV;
    int const (&dq)[3][2] = dequant[segmentation_enabled ? mb.segment_id : 0];
    bool any = false;
    auto const block = [&](int type, std::uint8_t& a, std::uint8_t& l, std::int16_t* out, int dc_q, int ac_q) {
        auto const& probs = entropy.coeff[type];
        int const first = type == TYPE_Y_AFTER_Y2 ? 1 : 0;
        int c = first;
        int ctx = a + l;
        bool data = false;
        if (bd.read(probs[coeff_bands[c]][ctx][0])) {
            data = true;
            for (;;) {
                std::uint8_t const* p = probs[coeff_bands[c]][ctx];
                // DCT_0 runs: no end of block may follow a zero.
                bool done = false;
                while (!bd.read(p[1])) {
                    if (c == 15) {
                        done = true;
                        break;
                    }
                    ++c;
                    p = probs[coeff_bands[c]][0];
                }
                if (done)
                    break;
                int v;
                if (!bd.read(p[2])) {
                    v = 1;
                } else if (!bd.read(p[3])) {
                    v = !bd.read(p[4]) ? 2 : (!bd.read(p[5]) ? 3 : 4);
                } else {
                    int cat;
                    if (!bd.read(p[6]))
                        cat = bd.read(p[7]);
                    else if (!bd.read(p[8]))
                        cat = 2 + bd.read(p[9]);
                    else
                        cat = 4 + bd.read(p[10]);
                    int extra = 0;
                    for (std::uint8_t const* q = pcats[cat]; *q; ++q)
                        extra = extra * 2 + bd.read(*q);
                    v = cat_bases[cat] + extra;
                }
                int const sign = bd.read(128);
                out[zigzag[c]] = static_cast<std::int16_t>((sign ? -v : v) * (c ? ac_q : dc_q));
                if (c == 15)
                    break;
                ++c;
                ctx = v == 1 ? 1 : 2;
                if (!bd.read(probs[coeff_bands[c]][ctx][0]))
                    break;
            }
        }
        a = l = data;
        any |= data;
    };
    if (has_y2)
        block(TYPE_Y2, above[8], left_nonzero[8], coefs[24], dq[1][0], dq[1][1]);
    int const y_type = has_y2 ? TYPE_Y_AFTER_Y2 : TYPE_Y_WITH_DC;
    for (int b = 0; b < 16; ++b)
        block(y_type, above[b & 3], left_nonzero[b >> 2], coefs[b], dq[0][0], dq[0][1]);
    for (int b = 0; b < 4; ++b)
        block(TYPE_UV, above[4 + (b & 1)], left_nonzero[4 + (b >> 1)], coefs[16 + b], dq[2][0], dq[2][1]);
    for (int b = 0; b < 4; ++b)
        block(TYPE_UV, above[6 + (b & 1)], left_nonzero[6 + (b >> 1)], coefs[20 + b], dq[2][0], dq[2][1]);
    return any;
}

namespace {

// The inverse DCT (14.4) of one block, added to the prediction at `dst`.
void idct_add(std::int16_t const* in, std::uint8_t* dst, std::ptrdiff_t stride)
{
    constexpr int c1 = 20091; // cos(pi/8) * sqrt(2) - 1, 16 bits
    constexpr int s1 = 35468; // sin(pi/8) * sqrt(2), 16 bits
    std::int16_t tmp[16];
    for (int i = 0; i < 4; ++i) {
        int const a1 = in[i] + in[8 + i];
        int const b1 = in[i] - in[8 + i];
        int t1 = (in[4 + i] * s1) >> 16;
        int t2 = in[12 + i] + ((in[12 + i] * c1) >> 16);
        int const cc = t1 - t2;
        t1 = in[4 + i] + ((in[4 + i] * c1) >> 16);
        t2 = (in[12 + i] * s1) >> 16;
        int const d1 = t1 + t2;
        tmp[i] = static_cast<std::int16_t>(a1 + d1);
        tmp[12 + i] = static_cast<std::int16_t>(a1 - d1);
        tmp[4 + i] = static_cast<std::int16_t>(b1 + cc);
        tmp[8 + i] = static_cast<std::int16_t>(b1 - cc);
    }
    for (int i = 0; i < 4; ++i) {
        std::int16_t const* ip = tmp + 4 * i;
        int const a1 = ip[0] + ip[2];
        int const b1 = ip[0] - ip[2];
        int t1 = (ip[1] * s1) >> 16;
        int t2 = ip[3] + ((ip[3] * c1) >> 16);
        int const cc = t1 - t2;
        t1 = ip[1] + ((ip[1] * c1) >> 16);
        t2 = (ip[3] * s1) >> 16;
        int const d1 = t1 + t2;
        std::uint8_t* row = dst + i * stride;
        row[0] = clamp255(row[0] + static_cast<std::int16_t>((a1 + d1 + 4) >> 3));
        row[3] = clamp255(row[3] + static_cast<std::int16_t>((a1 - d1 + 4) >> 3));
        row[1] = clamp255(row[1] + static_cast<std::int16_t>((b1 + cc + 4) >> 3));
        row[2] = clamp255(row[2] + static_cast<std::int16_t>((b1 - cc + 4) >> 3));
    }
}

// The inverse WHT (14.3): the 16 luma blocks' DC coefficients.
void inverse_wht(std::int16_t const* in, std::int16_t* out)
{
    std::int16_t tmp[16];
    for (int i = 0; i < 4; ++i) {
        int const a1 = in[i] + in[12 + i];
        int const b1 = in[4 + i] + in[8 + i];
        int const c1 = in[4 + i] - in[8 + i];
        int const d1 = in[i] - in[12 + i];
        tmp[i] = static_cast<std::int16_t>(a1 + b1);
        tmp[4 + i] = static_cast<std::int16_t>(c1 + d1);
        tmp[8 + i] = static_cast<std::int16_t>(a1 - b1);
        tmp[12 + i] = static_cast<std::int16_t>(d1 - c1);
    }
    for (int i = 0; i < 4; ++i) {
        std::int16_t const* ip = tmp + 4 * i;
        int const a1 = ip[0] + ip[3];
        int const b1 = ip[1] + ip[2];
        int const c1 = ip[1] - ip[2];
        int const d1 = ip[0] - ip[3];
        out[4 * i + 0] = static_cast<std::int16_t>((a1 + b1 + 3) >> 3);
        out[4 * i + 1] = static_cast<std::int16_t>((c1 + d1 + 3) >> 3);
        out[4 * i + 2] = static_cast<std::int16_t>((a1 - b1 + 3) >> 3);
        out[4 * i + 3] = static_cast<std::int16_t>((d1 - c1 + 3) >> 3);
    }
}

bool any_nonzero(std::int16_t const* c)
{
    for (int i = 0; i < 16; ++i) {
        if (c[i])
            return true;
    }
    return false;
}

// 16x16 / 8x8 prediction (12.2, 12.3): edges from the frame, whose border
// holds 127 above and 129 to the left; DC by what is in the frame.
void predict_block(std::uint8_t* dst, std::ptrdiff_t stride, int size, int mode, bool have_above, bool have_left)
{
    std::uint8_t const* above = dst - stride;
    int const shift = size == 16 ? 4 : 3;
    switch (mode) {
    case V_PRED:
        for (int r = 0; r < size; ++r)
            std::memcpy(dst + r * stride, above, static_cast<std::size_t>(size));
        break;
    case H_PRED:
        for (int r = 0; r < size; ++r)
            std::memset(dst + r * stride, dst[r * stride - 1], static_cast<std::size_t>(size));
        break;
    case TM_PRED: {
        int const p = above[-1];
        for (int r = 0; r < size; ++r) {
            int const l = dst[r * stride - 1];
            for (int c = 0; c < size; ++c)
                dst[r * stride + c] = clamp255(l + above[c] - p);
        }
        break;
    }
    default: { // DC_PRED
        int value = 128;
        if (have_above || have_left) {
            int sum = 0;
            int count_shift = shift - 1;
            if (have_above) {
                for (int c = 0; c < size; ++c)
                    sum += above[c];
                count_shift++;
            }
            if (have_left) {
                for (int r = 0; r < size; ++r)
                    sum += dst[r * stride - 1];
                count_shift++;
            }
            value = (sum + (1 << (count_shift - 1))) >> count_shift;
        }
        for (int r = 0; r < size; ++r)
            std::memset(dst + r * stride, value, static_cast<std::size_t>(size));
        break;
    }
    }
}

// A luma subblock's prediction (12.3): A[-1..7] above (A[-1] = P) and
// L[0..3] to the left.
void predict_subblock(std::uint8_t* dst, std::ptrdiff_t stride, int mode, std::uint8_t const* A, std::uint8_t const* L)
{
    auto avg3 = [](int x, int y, int z) { return static_cast<std::uint8_t>((x + y + y + z + 2) >> 2); };
    auto avg2 = [](int x, int y) { return static_cast<std::uint8_t>((x + y + 1) >> 1); };
    std::uint8_t B[4][4];
    int const E[9] = { L[3], L[2], L[1], L[0], A[-1], A[0], A[1], A[2], A[3] };
    auto avg3e = [&](int i) { return avg3(E[i - 1], E[i], E[i + 1]); };
    auto avg2e = [&](int i) { return avg2(E[i], E[i + 1]); };
    auto avg3a = [&](int i) { return avg3(A[i - 1], A[i], A[i + 1]); };
    auto avg2a = [&](int i) { return avg2(A[i], A[i + 1]); };
    auto avg3l = [&](int i) { return avg3(i == 0 ? A[-1] : L[i - 1], L[i], L[i + 1]); };
    switch (mode) {
    case B_DC_PRED: {
        int v = 4;
        for (int i = 0; i < 4; ++i)
            v += A[i] + L[i];
        v >>= 3;
        for (auto& r : B)
            std::fill(std::begin(r), std::end(r), static_cast<std::uint8_t>(v));
        break;
    }
    case B_TM_PRED:
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c)
                B[r][c] = clamp255(L[r] + A[c] - A[-1]);
        }
        break;
    case B_VE_PRED:
        for (int c = 0; c < 4; ++c)
            B[0][c] = B[1][c] = B[2][c] = B[3][c] = avg3a(c);
        break;
    case B_HE_PRED: {
        std::uint8_t const v3 = avg3(L[2], L[3], L[3]);
        for (int r = 0; r < 4; ++r) {
            std::uint8_t const v = r == 3 ? v3 : avg3l(r);
            B[r][0] = B[r][1] = B[r][2] = B[r][3] = v;
        }
        break;
    }
    case B_LD_PRED:
        B[0][0] = avg3a(1);
        B[0][1] = B[1][0] = avg3a(2);
        B[0][2] = B[1][1] = B[2][0] = avg3a(3);
        B[0][3] = B[1][2] = B[2][1] = B[3][0] = avg3a(4);
        B[1][3] = B[2][2] = B[3][1] = avg3a(5);
        B[2][3] = B[3][2] = avg3a(6);
        B[3][3] = avg3(A[6], A[7], A[7]);
        break;
    case B_RD_PRED:
        B[3][0] = avg3e(1);
        B[3][1] = B[2][0] = avg3e(2);
        B[3][2] = B[2][1] = B[1][0] = avg3e(3);
        B[3][3] = B[2][2] = B[1][1] = B[0][0] = avg3e(4);
        B[2][3] = B[1][2] = B[0][1] = avg3e(5);
        B[1][3] = B[0][2] = avg3e(6);
        B[0][3] = avg3e(7);
        break;
    case B_VR_PRED:
        B[3][0] = avg3e(2);
        B[2][0] = avg3e(3);
        B[3][1] = B[1][0] = avg3e(4);
        B[2][1] = B[0][0] = avg2e(4);
        B[3][2] = B[1][1] = avg3e(5);
        B[2][2] = B[0][1] = avg2e(5);
        B[3][3] = B[1][2] = avg3e(6);
        B[2][3] = B[0][2] = avg2e(6);
        B[1][3] = avg3e(7);
        B[0][3] = avg2e(7);
        break;
    case B_VL_PRED:
        B[0][0] = avg2a(0);
        B[1][0] = avg3a(1);
        B[2][0] = B[0][1] = avg2a(1);
        B[1][1] = B[3][0] = avg3a(2);
        B[2][1] = B[0][2] = avg2a(2);
        B[3][1] = B[1][2] = avg3a(3);
        B[2][2] = B[0][3] = avg2a(3);
        B[3][2] = B[1][3] = avg3a(4);
        B[2][3] = avg3a(5);
        B[3][3] = avg3a(6);
        break;
    case B_HD_PRED:
        B[3][0] = avg2e(0);
        B[3][1] = avg3e(1);
        B[2][0] = B[3][2] = avg2e(1);
        B[2][1] = B[3][3] = avg3e(2);
        B[2][2] = B[1][0] = avg2e(2);
        B[2][3] = B[1][1] = avg3e(3);
        B[1][2] = B[0][0] = avg2e(3);
        B[1][3] = B[0][1] = avg3e(4);
        B[0][2] = avg3e(5);
        B[0][3] = avg3e(6);
        break;
    default: // B_HU_PRED
        B[0][0] = avg2(L[0], L[1]);
        B[0][1] = avg3(L[0], L[1], L[2]);
        B[0][2] = B[1][0] = avg2(L[1], L[2]);
        B[0][3] = B[1][1] = avg3(L[1], L[2], L[3]);
        B[1][2] = B[2][0] = avg2(L[2], L[3]);
        B[1][3] = B[2][1] = avg3(L[2], L[3], L[3]);
        B[2][2] = B[2][3] = B[3][0] = B[3][1] = B[3][2] = B[3][3] = L[3];
        break;
    }
    for (int r = 0; r < 4; ++r)
        std::memcpy(dst + r * stride, B[r], 4);
}

// The prediction of a w x h block from a reference plane (18.3): the
// sample at (x, y) displaced by `mv` eighths, the plane's samples
// replicated beyond its edges (`plane_w` x `plane_h`, whole macroblocks).
void predict_from(Frame const& ref, int plane, int plane_w, int plane_h, int x, int y, Mv mv, int w, int h, std::uint8_t* dst,
    std::ptrdiff_t dst_stride, std::int16_t const (*filters)[6])
{
    std::uint8_t const* src = ref.origin(plane);
    std::ptrdiff_t const stride = ref.stride[plane];
    int const fx = mv.col & 7;
    int const fy = mv.row & 7;
    int const x0 = x + (mv.col >> 3) - 2;
    int const y0 = y + (mv.row >> 3) - 2;
    // The (w + 5) x (h + 5) samples the filters read.
    std::uint8_t block[21 * 21];
    std::uint8_t const* base;
    std::ptrdiff_t base_stride;
    if (x0 >= 0 && y0 >= 0 && x0 + w + 5 <= plane_w && y0 + h + 5 <= plane_h) {
        base = src + y0 * stride + x0;
        base_stride = stride;
    } else {
        for (int r = 0; r < h + 5; ++r) {
            std::uint8_t const* row = src + std::clamp(y0 + r, 0, plane_h - 1) * stride;
            for (int c = 0; c < w + 5; ++c)
                block[r * (w + 5) + c] = row[std::clamp(x0 + c, 0, plane_w - 1)];
        }
        base = block;
        base_stride = w + 5;
    }
    if (fx == 0 && fy == 0) {
        for (int r = 0; r < h; ++r)
            std::memcpy(dst + r * dst_stride, base + (r + 2) * base_stride + 2, static_cast<std::size_t>(w));
        return;
    }
    // First pass: horizontally, over the rows the vertical pass reads.
    std::uint8_t temp[21 * 16];
    std::int16_t const* hf = filters[fx];
    for (int r = 0; r < h + 5; ++r) {
        std::uint8_t const* s = base + r * base_stride;
        for (int c = 0; c < w; ++c) {
            int const sum = s[c] * hf[0] + s[c + 1] * hf[1] + s[c + 2] * hf[2] + s[c + 3] * hf[3] + s[c + 4] * hf[4] + s[c + 5] * hf[5];
            temp[r * 16 + c] = clamp255((sum + 64) >> 7);
        }
    }
    std::int16_t const* vf = filters[fy];
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            std::uint8_t const* s = temp + r * 16 + c;
            int const sum = s[0] * vf[0] + s[16] * vf[1] + s[32] * vf[2] + s[48] * vf[3] + s[64] * vf[4] + s[80] * vf[5];
            dst[r * dst_stride + c] = clamp255((sum + 64) >> 7);
        }
    }
}

}

void Vp8Decoder::Impl::predict_inter(MbInfo const& mb, int row, int col)
{
    Frame& cur = *refs[0];
    Frame const& ref = *refs[mb.ref_frame];
    std::int16_t const (*filters)[6] = tag.version == 0 ? sixtap_filters : bilinear_filters;
    int const luma_w = mb_cols * 16;
    int const luma_h = mb_rows * 16;
    std::uint8_t* y = cur.origin(0) + row * 16 * cur.stride[0] + col * 16;
    if (mb.y_mode != SPLITMV) {
        predict_from(ref, 0, luma_w, luma_h, col * 16, row * 16, mb.mv, 16, 16, y, cur.stride[0], filters);
    } else {
        for (int b = 0; b < 16; ++b) {
            int const bx = (b & 3) * 4;
            int const by = (b >> 2) * 4;
            predict_from(ref, 0, luma_w, luma_h, col * 16 + bx, row * 16 + by, mb.mvs[b], 4, 4, y + by * cur.stride[0] + bx, cur.stride[0], filters);
        }
    }
    // Chroma: each 4x4 block's vector the average of its four luma
    // subblocks' (18.1), in eighths of a chroma sample.
    auto const average = [](int a, int b, int c, int d) {
        int const s = a + b + c + d;
        return s >= 0 ? (s + 4) >> 3 : -((-s + 4) >> 3);
    };
    int const mask = tag.version == 3 ? ~7 : ~0;
    for (int plane = 1; plane < 3; ++plane) {
        std::uint8_t* c0 = cur.origin(plane) + row * 8 * cur.stride[plane] + col * 8;
        if (mb.y_mode != SPLITMV) {
            Mv const v { static_cast<std::int16_t>(average(mb.mv.row, mb.mv.row, mb.mv.row, mb.mv.row) & mask),
                static_cast<std::int16_t>(average(mb.mv.col, mb.mv.col, mb.mv.col, mb.mv.col) & mask) };
            predict_from(ref, plane, luma_w / 2, luma_h / 2, col * 8, row * 8, v, 8, 8, c0, cur.stride[plane], filters);
            continue;
        }
        for (int b = 0; b < 4; ++b) {
            int const bx = (b & 1) * 2;
            int const by = (b >> 1) * 2;
            Mv const* m0 = &mb.mvs[by * 4 + bx];
            Mv const v { static_cast<std::int16_t>(average(m0[0].row, m0[1].row, m0[4].row, m0[5].row) & mask),
                static_cast<std::int16_t>(average(m0[0].col, m0[1].col, m0[4].col, m0[5].col) & mask) };
            predict_from(ref, plane, luma_w / 2, luma_h / 2, col * 8 + bx * 2, row * 8 + by * 2, v, 4, 4, c0 + by * 2 * cur.stride[plane] + bx * 2,
                cur.stride[plane], filters);
        }
    }
}

void Vp8Decoder::Impl::reconstruct(MbInfo& mb, int row, int col, std::int16_t (*coefs)[16], bool has_coefs)
{
    Frame& cur = *refs[0];
    std::ptrdiff_t const ys = cur.stride[0];
    std::ptrdiff_t const cs = cur.stride[1];
    std::uint8_t* y = cur.origin(0) + row * 16 * ys + col * 16;
    std::uint8_t* u = cur.origin(1) + row * 8 * cs + col * 8;
    std::uint8_t* v = cur.origin(2) + row * 8 * cs + col * 8;
    bool const has_y2 = mb.y_mode != B_PRED && mb.y_mode != SPLITMV;
    if (has_coefs && has_y2) {
        std::int16_t dc[16];
        inverse_wht(coefs[24], dc);
        for (int b = 0; b < 16; ++b)
            coefs[b][0] = dc[b];
    }
    if (mb.ref_frame == INTRA_FRAME) {
        if (mb.y_mode == B_PRED) {
            // The four samples above and to the right of the macroblock,
            // for the subblocks on its right edge (12.3).
            std::uint8_t const* above_right = y - ys + 16;
            for (int b = 0; b < 16; ++b) {
                int const bx = (b & 3) * 4;
                int const by = (b >> 2) * 4;
                std::uint8_t* dst = y + by * ys + bx;
                std::uint8_t edge[13];
                std::uint8_t* A = edge + 1;
                A[-1] = dst[-ys - 1];
                for (int i = 0; i < 4; ++i)
                    A[i] = dst[-ys + i];
                for (int i = 0; i < 4; ++i)
                    A[4 + i] = bx == 12 ? above_right[i] : dst[-ys + 4 + i];
                std::uint8_t L[4];
                for (int i = 0; i < 4; ++i)
                    L[i] = dst[i * ys - 1];
                predict_subblock(dst, ys, mb.bmodes[b], A, L);
                if (has_coefs && any_nonzero(coefs[b]))
                    idct_add(coefs[b], dst, ys);
            }
        } else {
            predict_block(y, ys, 16, mb.y_mode, row > 0, col > 0);
        }
        predict_block(u, cs, 8, mb.uv_mode, row > 0, col > 0);
        predict_block(v, cs, 8, mb.uv_mode, row > 0, col > 0);
    } else {
        predict_inter(mb, row, col);
    }
    if (!has_coefs)
        return;
    if (mb.y_mode != B_PRED) {
        for (int b = 0; b < 16; ++b) {
            if (any_nonzero(coefs[b]))
                idct_add(coefs[b], y + (b >> 2) * 4 * ys + (b & 3) * 4, ys);
        }
    }
    for (int b = 0; b < 4; ++b) {
        if (any_nonzero(coefs[16 + b]))
            idct_add(coefs[16 + b], u + (b >> 1) * 4 * cs + (b & 1) * 4, cs);
        if (any_nonzero(coefs[20 + b]))
            idct_add(coefs[20 + b], v + (b >> 1) * 4 * cs + (b & 1) * 4, cs);
    }
}

// The loop filter (section 15; dixie_loopfilter.c).
namespace {

inline int s8(int x) { return x < -128 ? -128 : (x > 127 ? 127 : x); }

inline bool simple_threshold(std::uint8_t const* p, std::ptrdiff_t s, int limit)
{
    return std::abs(p[-s] - p[0]) * 2 + (std::abs(p[-2 * s] - p[s]) >> 1) <= limit;
}

inline bool normal_threshold(std::uint8_t const* p, std::ptrdiff_t s, int edge, int interior)
{
    int const I = interior;
    return simple_threshold(p, s, 2 * edge + I) && std::abs(p[-4 * s] - p[-3 * s]) <= I && std::abs(p[-3 * s] - p[-2 * s]) <= I
        && std::abs(p[-2 * s] - p[-s]) <= I && std::abs(p[3 * s] - p[2 * s]) <= I && std::abs(p[2 * s] - p[s]) <= I && std::abs(p[s] - p[0]) <= I;
}

inline bool high_edge_variance(std::uint8_t const* p, std::ptrdiff_t s, int threshold)
{
    return std::abs(p[-2 * s] - p[-s]) > threshold || std::abs(p[s] - p[0]) > threshold;
}

inline void filter_common(std::uint8_t* p, std::ptrdiff_t s, bool use_outer_taps)
{
    int const p1 = p[-2 * s], p0 = p[-s], q0 = p[0], q1 = p[s];
    int a = 3 * (q0 - p0);
    if (use_outer_taps)
        a += s8(p1 - q1);
    a = s8(a);
    int const f1 = (a + 4 > 127 ? 127 : a + 4) >> 3;
    int const f2 = (a + 3 > 127 ? 127 : a + 3) >> 3;
    p[-s] = clamp255(p0 + f2);
    p[0] = clamp255(q0 - f1);
    if (!use_outer_taps) {
        int const b = (f1 + 1) >> 1;
        p[-2 * s] = clamp255(p1 + b);
        p[s] = clamp255(q1 - b);
    }
}

inline void filter_mb_edge(std::uint8_t* p, std::ptrdiff_t s)
{
    int const p2 = p[-3 * s], p1 = p[-2 * s], p0 = p[-s], q0 = p[0], q1 = p[s], q2 = p[2 * s];
    int const w = s8(s8(p1 - q1) + 3 * (q0 - p0));
    int a = (27 * w + 63) >> 7;
    p[-s] = clamp255(p0 + a);
    p[0] = clamp255(q0 - a);
    a = (18 * w + 63) >> 7;
    p[-2 * s] = clamp255(p1 + a);
    p[s] = clamp255(q1 - a);
    a = (9 * w + 63) >> 7;
    p[-3 * s] = clamp255(p2 + a);
    p[2 * s] = clamp255(q2 - a);
}

// `count` positions along an edge, `along` apart, each filtered across
// (`across` apart).
void mb_edge(std::uint8_t* p, std::ptrdiff_t across, std::ptrdiff_t along, int count, int edge, int interior, int hev)
{
    for (int i = 0; i < count; ++i, p += along) {
        if (normal_threshold(p, across, edge, interior)) {
            if (high_edge_variance(p, across, hev))
                filter_common(p, across, true);
            else
                filter_mb_edge(p, across);
        }
    }
}

void subblock_edge(std::uint8_t* p, std::ptrdiff_t across, std::ptrdiff_t along, int count, int edge, int interior, int hev)
{
    for (int i = 0; i < count; ++i, p += along) {
        if (normal_threshold(p, across, edge, interior))
            filter_common(p, across, high_edge_variance(p, across, hev));
    }
}

void simple_edge(std::uint8_t* p, std::ptrdiff_t across, std::ptrdiff_t along, int limit)
{
    for (int i = 0; i < 16; ++i, p += along) {
        if (simple_threshold(p, across, limit))
            filter_common(p, across, true);
    }
}

}

void Vp8Decoder::Impl::loop_filter()
{
    Frame& cur = *refs[0];
    std::ptrdiff_t const ys = cur.stride[0];
    std::ptrdiff_t const cs = cur.stride[1];
    for (int row = 0; row < mb_rows; ++row) {
        for (int col = 0; col < mb_cols; ++col) {
            MbInfo const& mb = info(row, col);
            // calculate_filter_parameters
            int level = filter_level;
            if (segmentation_enabled) {
                level = segment_abs ? segment_lf[mb.segment_id] : level + segment_lf[mb.segment_id];
                level = std::clamp(level, 0, 63);
            }
            if (lf_delta_enabled) {
                level += ref_lf_deltas[mb.ref_frame];
                if (mb.ref_frame == INTRA_FRAME) {
                    if (mb.y_mode == B_PRED)
                        level += mode_lf_deltas[0];
                } else if (mb.y_mode == ZEROMV) {
                    level += mode_lf_deltas[1];
                } else if (mb.y_mode == SPLITMV) {
                    level += mode_lf_deltas[3];
                } else {
                    level += mode_lf_deltas[2];
                }
                level = std::clamp(level, 0, 63);
            }
            if (level == 0)
                continue;
            int interior = level;
            if (sharpness) {
                interior >>= sharpness > 4 ? 2 : 1;
                interior = std::min(interior, 9 - sharpness);
            }
            interior = std::max(interior, 1);
            int hev = level >= 15;
            if (level >= 40)
                hev++;
            if (level >= 20 && !tag.key_frame)
                hev++;
            bool const inner = mb.has_data || mb.y_mode == SPLITMV || mb.y_mode == B_PRED;
            std::uint8_t* y = cur.origin(0) + row * 16 * ys + col * 16;
            std::uint8_t* u = cur.origin(1) + row * 8 * cs + col * 8;
            std::uint8_t* v = cur.origin(2) + row * 8 * cs + col * 8;
            if (simple_filter) {
                int const mb_limit = (level + 2) * 2 + interior;
                int const b_limit = level * 2 + interior;
                if (col)
                    simple_edge(y, 1, ys, mb_limit);
                if (inner) {
                    for (int i = 4; i < 16; i += 4)
                        simple_edge(y + i, 1, ys, b_limit);
                }
                if (row)
                    simple_edge(y, ys, 1, mb_limit);
                if (inner) {
                    for (int i = 4; i < 16; i += 4)
                        simple_edge(y + i * ys, ys, 1, b_limit);
                }
                continue;
            }
            if (col) {
                mb_edge(y, 1, ys, 16, level + 2, interior, hev);
                mb_edge(u, 1, cs, 8, level + 2, interior, hev);
                mb_edge(v, 1, cs, 8, level + 2, interior, hev);
            }
            if (inner) {
                for (int i = 4; i < 16; i += 4)
                    subblock_edge(y + i, 1, ys, 16, level, interior, hev);
                subblock_edge(u + 4, 1, cs, 8, level, interior, hev);
                subblock_edge(v + 4, 1, cs, 8, level, interior, hev);
            }
            if (row) {
                mb_edge(y, ys, 1, 16, level + 2, interior, hev);
                mb_edge(u, cs, 1, 8, level + 2, interior, hev);
                mb_edge(v, cs, 1, 8, level + 2, interior, hev);
            }
            if (inner) {
                for (int i = 4; i < 16; i += 4)
                    subblock_edge(y + i * ys, ys, 1, 16, level, interior, hev);
                subblock_edge(u + 4 * cs, cs, 1, 8, level, interior, hev);
                subblock_edge(v + 4 * cs, cs, 1, 8, level, interior, hev);
            }
        }
    }
}

bool Vp8Decoder::Impl::decode(std::span<std::uint8_t const> data)
{
    std::optional<Vp8FrameTag> const parsed = parse_vp8_frame_tag(data);
    if (!parsed)
        return false;
    tag = *parsed;
    std::size_t const header_size = tag.key_frame ? 10 : 3;
    if (data.size() <= header_size + tag.first_partition_size)
        return false;
    if (tag.key_frame) {
        if (static_cast<long long>(tag.width) * tag.height > max_pixels)
            return false;
        int const cols = (tag.width + 15) / 16;
        int const rows = (tag.height + 15) / 16;
        if (cols != mb_cols || rows != mb_rows) {
            for (auto& ref : refs)
                ref.reset();
            spare.clear();
            output.reset();
            mb_info.assign(static_cast<std::size_t>(rows + 1) * static_cast<std::size_t>(cols + 1), MbInfo {});
        }
        width = tag.width;
        height = tag.height;
        mb_cols = cols;
        mb_rows = rows;
        have_key_frame = true;
    } else if (!have_key_frame || !refs[LAST_FRAME] || !refs[GOLDEN_FRAME] || !refs[ALTREF_FRAME]) {
        return false;
    }

    BoolDecoder bd;
    bd.init(data.subspan(header_size, tag.first_partition_size));
    // The state a broken frame must not leave changed.
    Entropy const entropy_before = entropy;
    if (tag.key_frame)
        entropy = default_entropy();
    if (!read_header(bd))
        return false;
    Entropy const saved = entropy;
    // Coefficient probability updates (13.4).
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 8; ++j) {
            for (int k = 0; k < 3; ++k) {
                for (int l = 0; l < 11; ++l) {
                    if (bd.read(coeff_update_probs[i][j][k][l]))
                        entropy.coeff[i][j][k][l] = static_cast<std::uint8_t>(bd.literal(8));
                }
            }
        }
    }
    skip_enabled = bd.literal(1);
    prob_skip = skip_enabled ? bd.literal(8) : 0;
    if (!tag.key_frame) {
        prob_intra = bd.literal(8);
        prob_last = bd.literal(8);
        prob_golden = bd.literal(8);
        if (bd.literal(1)) {
            for (std::uint8_t& p : entropy.ymode)
                p = static_cast<std::uint8_t>(bd.literal(8));
        }
        if (bd.literal(1)) {
            for (std::uint8_t& p : entropy.uv_mode)
                p = static_cast<std::uint8_t>(bd.literal(8));
        }
        for (int i = 0; i < 2; ++i) {
            for (int j = 0; j < 19; ++j) {
                if (bd.read(mv_update_probs[i][j])) {
                    int const x = bd.literal(7);
                    entropy.mv[i][j] = static_cast<std::uint8_t>(x ? x << 1 : 1);
                }
            }
        }
    }

    // The token partitions (9.5): their sizes, three bytes each but the
    // last's, after the first partition.
    std::uint8_t const* const sizes = data.data() + header_size + tag.first_partition_size;
    std::uint8_t const* const data_end = data.data() + data.size();
    std::size_t const sizes_bytes = static_cast<std::size_t>(3 * (partitions - 1));
    if (static_cast<std::size_t>(data_end - sizes) < sizes_bytes) {
        entropy = entropy_before;
        return false;
    }
    std::vector<BoolDecoder> token_decoders(static_cast<std::size_t>(partitions));
    std::uint8_t const* at = sizes + sizes_bytes;
    for (int i = 0; i < partitions; ++i) {
        std::size_t size;
        if (i < partitions - 1) {
            size = sizes[3 * i] | (sizes[3 * i + 1] << 8) | (static_cast<std::size_t>(sizes[3 * i + 2]) << 16);
            size = std::min<std::size_t>(size, static_cast<std::size_t>(data_end - at));
        } else {
            size = static_cast<std::size_t>(data_end - at);
        }
        token_decoders[static_cast<std::size_t>(i)].init(std::span<std::uint8_t const>(at, size));
        at += size;
    }

    // The frame to decode into: one no reference holds.
    std::shared_ptr<Frame> frame;
    for (auto const& candidate : spare) {
        if (candidate.use_count() == 1) {
            frame = candidate;
            break;
        }
    }
    if (!frame) {
        frame = std::make_shared<Frame>();
        frame->allocate(mb_cols, mb_rows);
        spare.push_back(frame);
    }
    refs[0] = frame;
    // The samples outside the frame intra prediction reads (12): 127 above
    // (the corner too, and four past the right edge), 129 to the left.
    for (int p = 0; p < 3; ++p) {
        int const size = p == 0 ? 16 : 8;
        std::uint8_t* o = frame->origin(p);
        std::ptrdiff_t const st = frame->stride[p];
        std::memset(o - st - 1, 127, static_cast<std::size_t>(mb_cols * size + 1 + 4));
        for (int y = 0; y < mb_rows * size; ++y)
            o[y * st - 1] = 129;
    }

    above_nonzero.assign(static_cast<std::size_t>(mb_cols), {});
    above_bmodes.assign(static_cast<std::size_t>(mb_cols) * 4, B_DC_PRED);
    // The border row and column of the mode info: intra, no motion.
    for (int c = -1; c < mb_cols; ++c)
        info(-1, c) = MbInfo {};
    for (int r = 0; r < mb_rows; ++r)
        info(r, -1) = MbInfo {};

    alignas(16) std::int16_t coefs[25][16];
    for (int row = 0; row < mb_rows; ++row) {
        BoolDecoder& tokens = token_decoders[static_cast<std::size_t>(row % partitions)];
        left_nonzero.fill(0);
        std::fill(std::begin(left_bmodes), std::end(left_bmodes), B_DC_PRED);
        for (int col = 0; col < mb_cols; ++col) {
            MbInfo& mb = info(row, col);
            if (update_segment_map)
                mb.segment_id = static_cast<std::uint8_t>(bd.tree(segment_tree, segment_probs));
            else if (tag.key_frame)
                mb.segment_id = 0;
            mb.skip = skip_enabled ? static_cast<std::uint8_t>(bd.read(prob_skip)) : 0;
            if (tag.key_frame)
                read_kf_modes(bd, mb, col);
            else
                read_inter_modes(bd, mb, row, col);
            bool has_coefs = false;
            if (!mb.skip) {
                std::memset(coefs, 0, sizeof coefs);
                has_coefs = read_tokens(tokens, mb, col, coefs);
            } else {
                // reset_mb_context: Y, U and V say empty; Y2 keeps its
                // state unless this macroblock would have had one.
                std::array<std::uint8_t, 9>& above = above_nonzero[static_cast<std::size_t>(col)];
                std::fill(above.begin(), above.begin() + 8, 0);
                std::fill(left_nonzero.begin(), left_nonzero.begin() + 8, 0);
                if (mb.y_mode != B_PRED && mb.y_mode != SPLITMV)
                    above[8] = left_nonzero[8] = 0;
            }
            mb.has_data = has_coefs;
            reconstruct(mb, row, col, coefs, has_coefs);
        }
        // The right edge's above-right samples for the next row: its own
        // last row's last sample, repeated (12.3).
        std::uint8_t* last = frame->origin(0) + (row * 16 + 15) * frame->stride[0] + mb_cols * 16;
        std::memset(last, last[-1], 4);
    }
    if (filter_level)
        loop_filter();

    if (!refresh_entropy)
        entropy = saved;
    // The reference updates (dixie.c): copies first, then refreshes.
    if (copy_to_altref == 1)
        refs[ALTREF_FRAME] = refs[LAST_FRAME];
    else if (copy_to_altref == 2)
        refs[ALTREF_FRAME] = refs[GOLDEN_FRAME];
    if (copy_to_golden == 1)
        refs[GOLDEN_FRAME] = refs[LAST_FRAME];
    else if (copy_to_golden == 2)
        refs[GOLDEN_FRAME] = refs[ALTREF_FRAME];
    if (refresh_golden)
        refs[GOLDEN_FRAME] = frame;
    if (refresh_altref)
        refs[ALTREF_FRAME] = frame;
    if (refresh_last)
        refs[LAST_FRAME] = frame;
    last_shown = tag.show_frame;
    output = tag.show_frame ? frame : output;
    refs[0].reset();
    return true;
}

}
