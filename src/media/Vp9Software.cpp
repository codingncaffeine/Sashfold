// VP9 decoded on the processor, for a machine whose graphics have no VP9
// decoder (or none we can reach), or a stream they do not take (profiles 1
// to 3): the same accelerator interface the hardware paths implement.
// Written from the VP9 Bitstream & Decoding Process Specification alone;
// held to the WebM project's test vectors frame for frame.
#include "media/Vp9Software.h"

#include "media/Vp9Data.h"
#include "media/Vp9SoftwareInternal.h"
#include "media/WorkerPool.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace sashfold::media {

namespace vp9 {

using namespace vp9data;

Probabilities Probabilities::defaults()
{
    Probabilities p;
    std::memcpy(p.tx, default_tx_probs, sizeof p.tx);
    std::memcpy(p.coef, default_coef_probs, sizeof p.coef);
    std::memcpy(p.skip, default_skip_prob, sizeof p.skip);
    std::memcpy(p.inter_mode, default_inter_mode_probs, sizeof p.inter_mode);
    std::memcpy(p.interp_filter, default_interp_filter_probs, sizeof p.interp_filter);
    std::memcpy(p.is_inter, default_is_inter_prob, sizeof p.is_inter);
    std::memcpy(p.comp_mode, default_comp_mode_prob, sizeof p.comp_mode);
    std::memcpy(p.single_ref, default_single_ref_prob, sizeof p.single_ref);
    std::memcpy(p.comp_ref, default_comp_ref_prob, sizeof p.comp_ref);
    std::memcpy(p.y_mode, default_y_mode_probs, sizeof p.y_mode);
    std::memcpy(p.uv_mode, default_uv_mode_probs, sizeof p.uv_mode);
    std::memcpy(p.partition, default_partition_probs, sizeof p.partition);
    std::memcpy(p.mv_joint, default_mv_joint_probs, sizeof p.mv_joint);
    std::memcpy(p.mv_sign, default_mv_sign_prob, sizeof p.mv_sign);
    std::memcpy(p.mv_class, default_mv_class_probs, sizeof p.mv_class);
    std::memcpy(p.mv_class0_bit, default_mv_class0_bit_prob, sizeof p.mv_class0_bit);
    std::memcpy(p.mv_bits, default_mv_bits_prob, sizeof p.mv_bits);
    std::memcpy(p.mv_class0_fr, default_mv_class0_fr_probs, sizeof p.mv_class0_fr);
    std::memcpy(p.mv_fr, default_mv_fr_probs, sizeof p.mv_fr);
    std::memcpy(p.mv_class0_hp, default_mv_class0_hp_prob, sizeof p.mv_class0_hp);
    std::memcpy(p.mv_hp, default_mv_hp_prob, sizeof p.mv_hp);
    return p;
}

void Counts::add(Counts const& other)
{
    // Every member is an array of the same unsigned type.
    static_assert(sizeof(Counts) % sizeof(std::uint32_t) == 0);
    auto* to = reinterpret_cast<std::uint32_t*>(this);
    auto const* from = reinterpret_cast<std::uint32_t const*>(&other);
    for (std::size_t i = 0; i < sizeof(Counts) / sizeof(std::uint32_t); ++i)
        to[i] += from[i];
}

bool BoolDecoder::init(std::span<std::uint8_t const> data)
{
    if (data.empty())
        return false;
    m_at = data.data();
    m_end = data.data() + data.size();
    m_value = 0;
    m_bits = -8;
    m_range = 255;
    fill();
    return !read(128); // the marker bit
}

void BoolDecoder::fill()
{
    int shift = 48 - m_bits;
    while (shift >= 0) {
        if (m_at == m_end) {
            // Past the data: zeros, for as long as anyone reads.
            m_bits = 0x4000;
            return;
        }
        m_value |= static_cast<std::uint64_t>(*m_at++) << shift;
        m_bits += 8;
        shift -= 8;
    }
}

void Picture::allocate(int w, int h, int sub_x, int sub_y, int depth)
{
    width = w;
    height = h;
    subsampling_x = sub_x;
    subsampling_y = sub_y;
    bit_depth = depth;
    int const aligned_w = ((w + 63) / 64) * 64;
    int const aligned_h = ((h + 63) / 64) * 64;
    std::size_t offset = 0;
    for (int i = 0; i < 3; ++i) {
        int const sx = i > 0 ? sub_x : 0;
        int const sy = i > 0 ? sub_y : 0;
        Plane& plane = planes[static_cast<std::size_t>(i)];
        plane.width = (w + sx) >> sx;
        plane.height = (h + sy) >> sy;
        plane.stride = aligned_w >> sx;
        plane.rows = aligned_h >> sy;
        plane.offset = offset;
        offset += static_cast<std::size_t>(plane.stride) * static_cast<std::size_t>(plane.rows);
    }
    std::size_t const bytes_needed = offset * (depth > 8 ? 2 : 1);
    if (bytes.size() != bytes_needed)
        bytes.assign(bytes_needed, 0);
}

}

namespace {

using namespace vp9;
using namespace vp9data;

// Counts the threads of a picture wait on: how far each tile column has
// decoded and each row of superblocks has been filtered. A waiter spins a
// little, then sleeps until a count it waits on moves.
class Progress {
public:
    void reset(std::size_t count, int value)
    {
        std::lock_guard lock(m_mutex);
        m_values.assign(count, value);
    }
    void set(std::size_t index, int value)
    {
        {
            std::lock_guard lock(m_mutex);
            m_values[index] = value;
        }
        m_changed.notify_all();
    }
    // Until every count in [first, end) is at least `value`.
    void wait(std::size_t first, std::size_t end, int value)
    {
        auto const ready = [&] {
            for (std::size_t i = first; i < end; ++i) {
                if (m_values[i] < value)
                    return false;
            }
            return true;
        };
        std::unique_lock lock(m_mutex);
        m_changed.wait(lock, ready);
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::vector<int> m_values;
};

// How many threads decode a picture: SASHFOLD_VP9_THREADS, or the machine's
// cores up to eight.
int picture_thread_count()
{
    if (char const* const forced = std::getenv("SASHFOLD_VP9_THREADS"))
        return std::clamp(std::atoi(forced), 1, 64);
    unsigned const cores = std::thread::hardware_concurrency();
    return std::clamp(static_cast<int>(cores), 1, 8);
}

int merge_prob(int pre_prob, std::uint32_t ct0, std::uint32_t ct1, unsigned count_sat, unsigned max_update_factor)
{
    std::uint32_t const den = ct0 + ct1;
    int const prob = den == 0 ? 128 : static_cast<int>(std::clamp<std::uint64_t>((static_cast<std::uint64_t>(ct0) * 256 + (den >> 1)) / den, 1, 255));
    unsigned const count = std::min<unsigned>(den, count_sat);
    unsigned const factor = max_update_factor * count / count_sat;
    return (pre_prob * static_cast<int>(256 - factor) + prob * static_cast<int>(factor) + 128) >> 8;
}

// merge_probs (8.4.2): the tree's node probabilities from the counts of
// its leaves; returns the count under node i.
std::uint32_t merge_probs(std::int8_t const* tree, int i, std::uint8_t const* pre, std::uint8_t* probs, std::uint32_t const* counts, unsigned count_sat,
    unsigned factor)
{
    int const s = tree[i];
    std::uint32_t const left = s <= 0 ? counts[-s] : merge_probs(tree, s, pre, probs, counts, count_sat, factor);
    int const r = tree[i + 1];
    std::uint32_t const right = r <= 0 ? counts[-r] : merge_probs(tree, r, pre, probs, counts, count_sat, factor);
    probs[i >> 1] = static_cast<std::uint8_t>(merge_prob(pre[i >> 1], left, right, count_sat, factor));
    return left + right;
}

constexpr unsigned count_sat = 20;
constexpr unsigned max_update_factor = 128;

void adapt_probs(std::int8_t const* tree, std::uint8_t const* pre, std::uint8_t* probs, std::uint32_t const* counts)
{
    merge_probs(tree, 0, pre, probs, counts, count_sat, max_update_factor);
}

std::uint8_t adapt_prob(std::uint8_t pre, std::uint32_t const* counts)
{
    return static_cast<std::uint8_t>(merge_prob(pre, counts[0], counts[1], count_sat, max_update_factor));
}

std::int8_t const small_token_tree[6] = { 0, 0, -0, 4, -1, -2 };
std::int8_t const binary_tree[2] = { -0, -1 };

class SoftwareVp9 final : public Vp9Accelerator {
public:
    SoftwareVp9(long long max_pixels, int threads)
        : m_max_pixels(max_pixels)
        , m_thread_count(threads > 0 ? threads : picture_thread_count())
    {
        init_tables();
        reset();
    }

    std::string const& device() const override { return m_device; }
    bool is_software() const override { return true; }

    bool decode(std::span<std::uint8_t const> frame, Vp9FrameHeader const& header) override
    {
        if (header.show_existing_frame)
            return true;
        if (!decode_frame(frame, header)) {
            // A broken frame leaves the references as they were; the next
            // key frame starts over.
            return false;
        }
        return true;
    }

    std::optional<Nv12Picture> read_last() override
    {
        if (!m_last)
            return std::nullopt;
        return to_picture(*m_last);
    }

    std::optional<Nv12Picture> read_slot(int slot) override
    {
        if (slot < 0 || slot >= 8 || !m_slots[static_cast<std::size_t>(slot)])
            return std::nullopt;
        return to_picture(*m_slots[static_cast<std::size_t>(slot)]);
    }

    void reset() override
    {
        for (auto& slot : m_slots)
            slot.reset();
        m_last.reset();
        for (auto& context : m_contexts)
            context = Probabilities::defaults();
        m_fc = Probabilities::defaults();
        m_last_width = m_last_height = 0;
        m_last_show_frame = false;
        m_last_intra_only = false;
        m_last_key_frame = false;
        m_have_last = false;
        m_prev_motion.clear();
        m_segment_ids.clear();
        m_prev_segment_ids.clear();
    }

private:
    bool decode_frame(std::span<std::uint8_t const> data, Vp9FrameHeader const& h);
    bool read_compressed_header(std::span<std::uint8_t const> data, Vp9FrameHeader const& h);
    void adapt(Vp9FrameHeader const& h, Probabilities const& pre, Counts const& counts);
    std::optional<Nv12Picture> to_picture(Picture const& pic) const;

    std::string m_device = "software (Sashfold's own VP9 decoder)";
    long long m_max_pixels;
    int m_thread_count;
    std::unique_ptr<WorkerPool> m_pool;

    std::array<std::shared_ptr<Picture>, 8> m_slots;
    std::shared_ptr<Picture> m_last;
    std::vector<std::shared_ptr<Picture>> m_spare; // pictures no slot holds, to decode into again

    Probabilities m_contexts[4];
    Probabilities m_fc;

    // The frame being decoded.
    FrameState m_frame;
    std::vector<ModeInfo> m_modes;
    std::vector<std::uint8_t> m_segment_ids;
    std::vector<std::uint8_t> m_prev_segment_ids;
    std::vector<PrevMotion> m_prev_motion;
    std::vector<std::uint8_t> m_above_nonzero[3];
    std::vector<std::uint8_t> m_above_partition;
    std::vector<std::uint8_t> m_above_seg_pred;
    std::vector<std::unique_ptr<TileDecoder>> m_tiles;
    Progress m_decoded; // superblock rows each tile column has decoded
    Progress m_filtered; // superblocks each row has filtered

    // What the frame before left.
    int m_last_width = 0;
    int m_last_height = 0;
    bool m_last_show_frame = false;
    bool m_last_intra_only = false;
    bool m_last_key_frame = false;
    bool m_have_last = false;
};

bool SoftwareVp9::read_compressed_header(std::span<std::uint8_t const> data, Vp9FrameHeader const& h)
{
    BoolDecoder in;
    if (!in.init(data))
        return false;
    Probabilities& p = m_fc;

    auto const inv_recenter_nonneg = [](int v, int m) {
        if (v > 2 * m)
            return v;
        if (v & 1)
            return m - ((v + 1) >> 1);
        return m + (v >> 1);
    };
    auto const decode_term_subexp = [&in] {
        if (!in.literal(1))
            return in.literal(4);
        if (!in.literal(1))
            return in.literal(4) + 16;
        if (!in.literal(1))
            return in.literal(5) + 32;
        int const v = in.literal(7);
        if (v < 65)
            return v + 64;
        int const bit = in.literal(1);
        return (v << 1) - 1 + bit;
    };
    auto const diff_update_prob = [&](std::uint8_t& prob) {
        if (!in.read(252))
            return;
        int const delta = decode_term_subexp();
        int const v = inv_map_table[std::min(delta, 254)];
        int m = prob - 1;
        if ((m << 1) <= 255)
            m = 1 + inv_recenter_nonneg(v, m);
        else
            m = 255 - inv_recenter_nonneg(v, 255 - 1 - m);
        prob = static_cast<std::uint8_t>(std::clamp(m, 1, 255));
    };
    auto const update_mv_prob = [&in](std::uint8_t& prob) {
        if (in.read(252))
            prob = static_cast<std::uint8_t>((in.literal(7) << 1) | 1);
    };

    // read_tx_mode
    if (h.lossless) {
        m_frame.tx_mode = ONLY_4X4;
    } else {
        m_frame.tx_mode = in.literal(2);
        if (m_frame.tx_mode == ALLOW_32X32)
            m_frame.tx_mode += in.literal(1);
    }
    if (m_frame.tx_mode == TX_MODE_SELECT) {
        for (int i = 0; i < 2; ++i)
            diff_update_prob(p.tx[TX_8X8][i][0]);
        for (int i = 0; i < 2; ++i) {
            for (int j = 0; j < 2; ++j)
                diff_update_prob(p.tx[TX_16X16][i][j]);
        }
        for (int i = 0; i < 2; ++i) {
            for (int j = 0; j < 3; ++j)
                diff_update_prob(p.tx[TX_32X32][i][j]);
        }
    }
    // read_coef_probs
    int const max_tx = tx_mode_to_biggest_tx_size[m_frame.tx_mode];
    for (int tx = TX_4X4; tx <= max_tx; ++tx) {
        if (!in.literal(1))
            continue;
        for (int i = 0; i < 2; ++i) {
            for (int j = 0; j < 2; ++j) {
                for (int k = 0; k < 6; ++k) {
                    int const max_l = k == 0 ? 3 : 6;
                    for (int l = 0; l < max_l; ++l) {
                        for (int m = 0; m < 3; ++m)
                            diff_update_prob(p.coef[tx][i][j][k][l][m]);
                    }
                }
            }
        }
    }
    for (auto& prob : p.skip)
        diff_update_prob(prob);
    if (h.intra())
        return true;

    for (auto& context : p.inter_mode) {
        for (auto& prob : context)
            diff_update_prob(prob);
    }
    if (h.interp_filter == switchable_filter) {
        for (auto& context : p.interp_filter) {
            for (auto& prob : context)
                diff_update_prob(prob);
        }
    }
    for (auto& prob : p.is_inter)
        diff_update_prob(prob);

    // frame_reference_mode
    bool compound_allowed = false;
    for (int i = 1; i < 3; ++i) {
        if (h.ref_sign_bias[static_cast<std::size_t>(i + 1)] != h.ref_sign_bias[1])
            compound_allowed = true;
    }
    m_frame.reference_mode = SINGLE_REFERENCE;
    if (compound_allowed && in.literal(1)) {
        m_frame.reference_mode = in.literal(1) ? REFERENCE_MODE_SELECT : COMPOUND_REFERENCE;
        // setup_compound_reference_mode
        if (h.ref_sign_bias[LAST_FRAME] == h.ref_sign_bias[GOLDEN_FRAME]) {
            m_frame.comp_fixed_ref = ALTREF_FRAME;
            m_frame.comp_var_ref[0] = LAST_FRAME;
            m_frame.comp_var_ref[1] = GOLDEN_FRAME;
        } else if (h.ref_sign_bias[LAST_FRAME] == h.ref_sign_bias[ALTREF_FRAME]) {
            m_frame.comp_fixed_ref = GOLDEN_FRAME;
            m_frame.comp_var_ref[0] = LAST_FRAME;
            m_frame.comp_var_ref[1] = ALTREF_FRAME;
        } else {
            m_frame.comp_fixed_ref = LAST_FRAME;
            m_frame.comp_var_ref[0] = GOLDEN_FRAME;
            m_frame.comp_var_ref[1] = ALTREF_FRAME;
        }
    }
    // frame_reference_mode_probs
    if (m_frame.reference_mode == REFERENCE_MODE_SELECT) {
        for (auto& prob : p.comp_mode)
            diff_update_prob(prob);
    }
    if (m_frame.reference_mode != COMPOUND_REFERENCE) {
        for (auto& context : p.single_ref) {
            diff_update_prob(context[0]);
            diff_update_prob(context[1]);
        }
    }
    if (m_frame.reference_mode != SINGLE_REFERENCE) {
        for (auto& prob : p.comp_ref)
            diff_update_prob(prob);
    }
    for (auto& group : p.y_mode) {
        for (auto& prob : group)
            diff_update_prob(prob);
    }
    for (auto& context : p.partition) {
        for (auto& prob : context)
            diff_update_prob(prob);
    }
    // mv_probs
    for (auto& prob : p.mv_joint)
        update_mv_prob(prob);
    for (int i = 0; i < 2; ++i) {
        update_mv_prob(p.mv_sign[i]);
        for (auto& prob : p.mv_class[i])
            update_mv_prob(prob);
        update_mv_prob(p.mv_class0_bit[i]);
        for (auto& prob : p.mv_bits[i])
            update_mv_prob(prob);
    }
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 2; ++j) {
            for (auto& prob : p.mv_class0_fr[i][j])
                update_mv_prob(prob);
        }
        for (auto& prob : p.mv_fr[i])
            update_mv_prob(prob);
    }
    if (h.allow_high_precision_mv) {
        for (int i = 0; i < 2; ++i) {
            update_mv_prob(p.mv_class0_hp[i]);
            update_mv_prob(p.mv_hp[i]);
        }
    }
    return true;
}

// refresh_probs (6.1.2) with the adaptation of 8.4: the probabilities the
// frame started from (`pre`), merged with what it read.
void SoftwareVp9::adapt(Vp9FrameHeader const& h, Probabilities const& pre, Counts const& c)
{
    Probabilities out = pre;
    if (h.intra()) {
        // load_probs2 is not invoked: the size and skip probabilities stay
        // as this frame had them.
        std::memcpy(out.tx, m_fc.tx, sizeof out.tx);
        std::memcpy(out.skip, m_fc.skip, sizeof out.skip);
    }
    unsigned const update_factor = h.intra() ? 112 : (m_last_key_frame ? 128 : 112);
    for (int t = 0; t < 4; ++t) {
        for (int i = 0; i < 2; ++i) {
            for (int j = 0; j < 2; ++j) {
                for (int k = 0; k < 6; ++k) {
                    int const max_l = k == 0 ? 3 : 6;
                    for (int l = 0; l < max_l; ++l) {
                        merge_probs(small_token_tree, 2, pre.coef[t][i][j][k][l], out.coef[t][i][j][k][l], c.token[t][i][j][k][l], 24, update_factor);
                        merge_probs(binary_tree, 0, pre.coef[t][i][j][k][l], out.coef[t][i][j][k][l], c.more_coefs[t][i][j][k][l], 24, update_factor);
                    }
                }
            }
        }
    }
    if (!h.intra()) {
        for (int i = 0; i < 4; ++i)
            out.is_inter[i] = adapt_prob(pre.is_inter[i], c.is_inter[i]);
        for (int i = 0; i < 5; ++i)
            out.comp_mode[i] = adapt_prob(pre.comp_mode[i], c.comp_mode[i]);
        for (int i = 0; i < 5; ++i)
            out.comp_ref[i] = adapt_prob(pre.comp_ref[i], c.comp_ref[i]);
        for (int i = 0; i < 5; ++i) {
            for (int j = 0; j < 2; ++j)
                out.single_ref[i][j] = adapt_prob(pre.single_ref[i][j], c.single_ref[i][j]);
        }
        for (int i = 0; i < 7; ++i)
            adapt_probs(trees::inter_mode, pre.inter_mode[i], out.inter_mode[i], c.inter_mode[i]);
        for (int i = 0; i < 4; ++i)
            adapt_probs(trees::intra_mode, pre.y_mode[i], out.y_mode[i], c.intra_mode[i]);
        for (int i = 0; i < 10; ++i)
            adapt_probs(trees::intra_mode, pre.uv_mode[i], out.uv_mode[i], c.uv_mode[i]);
        for (int i = 0; i < 16; ++i)
            adapt_probs(trees::partition, pre.partition[i], out.partition[i], c.partition[i]);
        for (int i = 0; i < 3; ++i)
            out.skip[i] = adapt_prob(pre.skip[i], c.skip[i]);
        if (h.interp_filter == switchable_filter) {
            for (int i = 0; i < 4; ++i)
                adapt_probs(trees::interp_filter, pre.interp_filter[i], out.interp_filter[i], c.interp_filter[i]);
        }
        if (m_frame.tx_mode == TX_MODE_SELECT) {
            for (int i = 0; i < 2; ++i) {
                adapt_probs(trees::tx_size_8, pre.tx[TX_8X8][i], out.tx[TX_8X8][i], c.tx[TX_8X8][i]);
                adapt_probs(trees::tx_size_16, pre.tx[TX_16X16][i], out.tx[TX_16X16][i], c.tx[TX_16X16][i]);
                adapt_probs(trees::tx_size_32, pre.tx[TX_32X32][i], out.tx[TX_32X32][i], c.tx[TX_32X32][i]);
            }
        }
        adapt_probs(trees::mv_joint, pre.mv_joint, out.mv_joint, c.mv_joint);
        for (int i = 0; i < 2; ++i) {
            out.mv_sign[i] = adapt_prob(pre.mv_sign[i], c.mv_sign[i]);
            adapt_probs(trees::mv_class, pre.mv_class[i], out.mv_class[i], c.mv_class[i]);
            out.mv_class0_bit[i] = adapt_prob(pre.mv_class0_bit[i], c.mv_class0_bit[i]);
            for (int j = 0; j < 10; ++j)
                out.mv_bits[i][j] = adapt_prob(pre.mv_bits[i][j], c.mv_bits[i][j]);
            for (int j = 0; j < 2; ++j)
                adapt_probs(trees::mv_fr, pre.mv_class0_fr[i][j], out.mv_class0_fr[i][j], c.mv_class0_fr[i][j]);
            adapt_probs(trees::mv_fr, pre.mv_fr[i], out.mv_fr[i], c.mv_fr[i]);
            if (h.allow_high_precision_mv) {
                out.mv_class0_hp[i] = adapt_prob(pre.mv_class0_hp[i], c.mv_class0_hp[i]);
                out.mv_hp[i] = adapt_prob(pre.mv_hp[i], c.mv_hp[i]);
            }
        }
    }
    m_fc = out;
}

bool SoftwareVp9::decode_frame(std::span<std::uint8_t const> data, Vp9FrameHeader const& h)
{
    // What this decoder takes: the sizes and formats a profile allows.
    if (h.width <= 0 || h.height <= 0 || static_cast<long long>(h.width) * h.height > m_max_pixels)
        return false;
    if (h.bit_depth != 8 && h.bit_depth != 10 && h.bit_depth != 12)
        return false;
    if (h.profile >= 2 && h.bit_depth == 8)
        return false;
    // An inter frame needs its references, of its depth and sampling, and
    // one at least of a size it may scale from (7.2.5); a block that reads
    // one that is not is not predicted.
    auto const scalable = [&h](Picture const& ref) {
        return 2 * h.width >= ref.width && 2 * h.height >= ref.height && h.width <= 16 * ref.width && h.height <= 16 * ref.height;
    };
    if (!h.intra()) {
        bool any_scalable = false;
        for (int i = 0; i < 3; ++i) {
            auto const& ref = m_slots[static_cast<std::size_t>(h.ref_frame_idx[static_cast<std::size_t>(i)])];
            if (!ref || ref->bit_depth != h.bit_depth || ref->subsampling_x != h.subsampling_x || ref->subsampling_y != h.subsampling_y)
                return false;
            any_scalable |= scalable(*ref);
        }
        if (!any_scalable)
            return false;
    }

    FrameState& f = m_frame;
    f = FrameState {};
    f.header = &h;
    f.mi_cols = (h.width + 7) >> 3;
    f.mi_rows = (h.height + 7) >> 3;
    f.sb64_cols = (f.mi_cols + 7) >> 3;
    f.sb64_rows = (f.mi_rows + 7) >> 3;
    f.high_bit_depth = h.bit_depth > 8;
    auto const mi_count = static_cast<std::size_t>(f.mi_cols) * static_cast<std::size_t>(f.mi_rows);

    // compute_image_size (7.2.6).
    bool const size_changed = !m_have_last || h.width != m_last_width || h.height != m_last_height;
    if (size_changed || m_prev_segment_ids.size() != mi_count) {
        m_prev_segment_ids.assign(mi_count, 0);
        m_segment_ids.assign(mi_count, 0);
    }
    f.use_prev_frame_mvs = !size_changed && m_last_show_frame && !h.error_resilient && !h.intra() && !m_last_intra_only && m_prev_motion.size() == mi_count;

    // setup_past_independence and the frame contexts (6.2).
    int context_index = h.frame_context_idx;
    if (h.intra() || h.error_resilient) {
        std::fill(m_prev_segment_ids.begin(), m_prev_segment_ids.end(), std::uint8_t { 0 });
        Probabilities const defaults = Probabilities::defaults();
        if (h.key_frame || h.error_resilient || h.reset_frame_context == 3) {
            for (auto& context : m_contexts)
                context = defaults;
        } else if (h.reset_frame_context == 2) {
            m_contexts[context_index] = defaults;
        }
        context_index = 0;
    }
    m_fc = m_contexts[context_index];
    Probabilities const pre = m_fc;

    auto const header_end = static_cast<std::size_t>(h.uncompressed_header_size) + static_cast<std::size_t>(h.compressed_header_size);
    if (header_end > data.size())
        return false;
    f.tx_mode = ONLY_4X4;
    if (!read_compressed_header(data.subspan(static_cast<std::size_t>(h.uncompressed_header_size), static_cast<std::size_t>(h.compressed_header_size)), h))
        return false;
    f.probs = &m_fc;

    // The picture to decode into: one no slot holds.
    std::shared_ptr<Picture> picture;
    for (auto it = m_spare.begin(); it != m_spare.end(); ++it) {
        if (it->use_count() == 1) {
            picture = *it;
            break;
        }
    }
    if (!picture) {
        picture = std::make_shared<Picture>();
        m_spare.push_back(picture);
    }
    picture->allocate(h.width, h.height, h.subsampling_x, h.subsampling_y, h.bit_depth);
    picture->color_space = h.color_space;
    picture->color_range = h.color_range;
    f.picture = picture.get();

    for (int i = 0; i < 3 && !h.intra(); ++i) {
        Picture const* ref = m_slots[static_cast<std::size_t>(h.ref_frame_idx[static_cast<std::size_t>(i)])].get();
        Reference& r = f.references[static_cast<std::size_t>(i)];
        r.picture = ref;
        r.valid = scalable(*ref);
        r.x_scale = (ref->width << 14) / h.width;
        r.y_scale = (ref->height << 14) / h.height;
        r.x_step = (16 * r.x_scale) >> 14;
        r.y_step = (16 * r.y_scale) >> 14;
    }

    // Per segment: quantizers (8.6.1) and filter levels (8.8.1).
    int const depth_index = (h.bit_depth - 8) >> 1;
    for (int segment = 0; segment < 8; ++segment) {
        int const qindex = vp9_segment_qindex(h, segment);
        auto const dc_q = [&](int delta) { return dc_qlookup[depth_index][std::clamp(qindex + delta, 0, 255)]; };
        auto const ac_q = [&](int delta) { return ac_qlookup[depth_index][std::clamp(qindex + delta, 0, 255)]; };
        f.dequant[segment][0][0] = dc_q(h.delta_q_y_dc);
        f.dequant[segment][0][1] = ac_q(0);
        f.dequant[segment][1][0] = dc_q(h.delta_q_uv_dc);
        f.dequant[segment][1][1] = ac_q(h.delta_q_uv_ac);
        auto const levels = vp9_segment_filter_levels(h, segment);
        for (int ref = 0; ref < 4; ++ref) {
            for (int mode = 0; mode < 2; ++mode)
                f.filter_levels[segment][ref][mode] = levels[static_cast<std::size_t>(ref)][static_cast<std::size_t>(mode)];
        }
    }

    // The per-frame arrays, and the above contexts cleared.
    if (m_modes.size() != mi_count)
        m_modes.assign(mi_count, ModeInfo {});
    f.modes = m_modes.data();
    f.segment_ids = m_segment_ids.data();
    f.prev_segment_ids = m_prev_segment_ids.data();
    f.prev_motion = f.use_prev_frame_mvs ? m_prev_motion.data() : nullptr;
    auto const above_count = static_cast<std::size_t>(f.sb64_cols) * 16;
    for (int plane = 0; plane < 3; ++plane) {
        m_above_nonzero[plane].assign(above_count, 0);
        f.above_nonzero[plane] = m_above_nonzero[plane].data();
    }
    m_above_partition.assign(static_cast<std::size_t>(f.sb64_cols) * 8, 0);
    m_above_seg_pred.assign(static_cast<std::size_t>(f.sb64_cols) * 8, 0);
    f.above_partition = m_above_partition.data();
    f.above_seg_pred = m_above_seg_pred.data();

    // The tiles (6.4): their bytes found first, then each column of them
    // decoded by one thread, top to bottom.
    int const tile_cols = 1 << h.tile_cols_log2;
    int const tile_rows = 1 << h.tile_rows_log2;
    auto const tile_offset = [](int tile, int mis, int log2) {
        int const sbs = (mis + 7) >> 3;
        int const offset = ((tile * sbs) >> log2) << 3;
        return std::min(offset, mis);
    };
    std::vector<std::span<std::uint8_t const>> tile_data(static_cast<std::size_t>(tile_cols * tile_rows));
    std::size_t at = header_end;
    for (int row = 0; row < tile_rows; ++row) {
        for (int col = 0; col < tile_cols; ++col) {
            bool const last = row == tile_rows - 1 && col == tile_cols - 1;
            std::size_t size;
            if (last) {
                size = data.size() - at;
            } else {
                if (at + 4 > data.size())
                    return false;
                size = (static_cast<std::size_t>(data[at]) << 24) | (static_cast<std::size_t>(data[at + 1]) << 16)
                    | (static_cast<std::size_t>(data[at + 2]) << 8) | data[at + 3];
                at += 4;
                if (size > data.size() - at)
                    return false;
            }
            tile_data[static_cast<std::size_t>(row * tile_cols + col)] = data.subspan(at, size);
            at += size;
        }
    }
    while (static_cast<int>(m_tiles.size()) < tile_cols)
        m_tiles.push_back(nullptr);
    for (int col = 0; col < tile_cols; ++col) {
        auto& tile = m_tiles[static_cast<std::size_t>(col)];
        tile = std::make_unique<TileDecoder>(f);
    }
    // Each thread takes a tile column while one is left, then a row of
    // superblocks to filter: a row once the row below it is decoded in
    // every column (its samples are the next row's intra prediction's
    // until then) and two superblocks behind the row above.
    bool const filter = h.loop_filter.level != 0;
    int const sb_rows = f.sb64_rows;
    int const sb_cols = f.sb64_cols;
    m_decoded.reset(static_cast<std::size_t>(tile_cols), 0);
    m_filtered.reset(static_cast<std::size_t>(sb_rows), 0);
    std::atomic<int> next_column { 0 };
    std::atomic<int> next_row { 0 };
    std::atomic<bool> failed { false };
    auto const work = [&] {
        for (;;) {
            int const col = next_column.fetch_add(1);
            if (col >= tile_cols)
                break;
            TileDecoder& tile = *m_tiles[static_cast<std::size_t>(col)];
            tile.on_row = [this, col](int rows) { m_decoded.set(static_cast<std::size_t>(col), rows); };
            int const col_start = tile_offset(col, f.mi_cols, h.tile_cols_log2);
            int const col_end = tile_offset(col + 1, f.mi_cols, h.tile_cols_log2);
            for (int row = 0; row < tile_rows; ++row) {
                int const row_start = tile_offset(row, f.mi_rows, h.tile_rows_log2);
                int const row_end = tile_offset(row + 1, f.mi_rows, h.tile_rows_log2);
                if (!tile.decode(tile_data[static_cast<std::size_t>(row * tile_cols + col)], row_start, row_end, col_start, col_end))
                    failed = true;
            }
            // Done, or given up on: no one waits on this column again.
            m_decoded.set(static_cast<std::size_t>(col), sb_rows);
        }
        if (!filter)
            return;
        for (;;) {
            int const row = next_row.fetch_add(1);
            if (row >= sb_rows)
                return;
            m_decoded.wait(0, static_cast<std::size_t>(tile_cols), std::min(row + 2, sb_rows));
            for (int col = 0; col < sb_cols; ++col) {
                if (row > 0)
                    m_filtered.wait(static_cast<std::size_t>(row - 1), static_cast<std::size_t>(row), std::min(col + 2, sb_cols));
                if (!failed)
                    loop_filter_superblock(f, row, col);
                m_filtered.set(static_cast<std::size_t>(row), col + 1);
            }
        }
    };
    int const helpers = std::min(m_thread_count, std::max(tile_cols, filter ? sb_rows : 1)) - 1;
    if (helpers > 0) {
        if (!m_pool)
            m_pool = std::make_unique<WorkerPool>(m_thread_count - 1);
        m_pool->start(work);
        work();
        m_pool->wait();
    } else {
        work();
    }
    if (failed)
        return false;

    // refresh_probs (6.1.2).
    if (!h.error_resilient && !h.frame_parallel_decoding) {
        Counts counts {};
        for (int col = 0; col < tile_cols; ++col)
            counts.add(m_tiles[static_cast<std::size_t>(col)]->counts);
        adapt(h, pre, counts);
    }
    if (h.refresh_frame_context)
        m_contexts[context_index] = m_fc;

    // The segment map for the next frame (8.1 step 3), and the motion.
    if (h.segmentation.enabled && h.segmentation.update_map)
        std::swap(m_prev_segment_ids, m_segment_ids);
    m_prev_motion.resize(mi_count);
    for (std::size_t i = 0; i < mi_count; ++i) {
        ModeInfo const& mi = m_modes[i];
        PrevMotion& prev = m_prev_motion[i];
        prev.ref_frame[0] = mi.ref_frame[0];
        prev.ref_frame[1] = mi.ref_frame[1];
        prev.mv[0] = mi.mv[0][3];
        prev.mv[1] = mi.mv[1][3];
    }

    // The reference update (8.10).
    for (int slot = 0; slot < 8; ++slot) {
        if (h.refresh_frame_flags & (1u << slot))
            m_slots[static_cast<std::size_t>(slot)] = picture;
    }
    m_last = h.show_frame ? picture : nullptr;
    m_last_width = h.width;
    m_last_height = h.height;
    m_last_show_frame = h.show_frame;
    m_last_intra_only = h.intra_only;
    m_last_key_frame = h.key_frame;
    m_have_last = true;
    return true;
}

std::optional<Nv12Picture> SoftwareVp9::to_picture(Picture const& pic) const
{
    Nv12Picture out;
    out.width = pic.width;
    out.height = pic.height;
    auto const& y = pic.planes[0];
    auto const& u = pic.planes[1];
    auto const& v = pic.planes[2];
    if (pic.bit_depth == 8 && pic.subsampling_x == 1 && pic.subsampling_y == 1) {
        out.luma.resize(static_cast<std::size_t>(pic.width) * static_cast<std::size_t>(pic.height));
        std::uint8_t const* src = pic.plane<std::uint8_t>(0);
        for (int row = 0; row < pic.height; ++row)
            std::memcpy(out.luma.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(pic.width),
                src + static_cast<std::size_t>(row) * static_cast<std::size_t>(y.stride), static_cast<std::size_t>(pic.width));
        int const cw = out.chroma_width();
        int const ch = out.chroma_height();
        out.chroma.resize(static_cast<std::size_t>(cw) * 2 * static_cast<std::size_t>(ch));
        std::uint8_t const* cb = pic.plane<std::uint8_t>(1);
        std::uint8_t const* cr = pic.plane<std::uint8_t>(2);
        for (int row = 0; row < ch; ++row) {
            std::uint8_t* to = out.chroma.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(cw) * 2;
            std::uint8_t const* b = cb + static_cast<std::size_t>(row) * static_cast<std::size_t>(u.stride);
            std::uint8_t const* r = cr + static_cast<std::size_t>(row) * static_cast<std::size_t>(v.stride);
            for (int x = 0; x < cw; ++x) {
                to[2 * x] = b[x];
                to[2 * x + 1] = r[x];
            }
        }
        return out;
    }
    Nv12Picture::Planar planar;
    planar.bit_depth_luma = planar.bit_depth_chroma = pic.bit_depth;
    if (pic.subsampling_x && pic.subsampling_y)
        planar.chroma_format = 1;
    else if (pic.subsampling_x)
        planar.chroma_format = 2;
    else if (pic.subsampling_y)
        planar.chroma_format = 4;
    else
        planar.chroma_format = 3;
    planar.chroma_width = u.width;
    planar.chroma_height = u.height;
    auto const copy = [&pic](int plane, std::vector<std::uint16_t>& to) {
        auto const& p = pic.planes[static_cast<std::size_t>(plane)];
        to.resize(static_cast<std::size_t>(p.width) * static_cast<std::size_t>(p.height));
        for (int row = 0; row < p.height; ++row) {
            std::uint16_t* line = to.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(p.width);
            if (pic.bit_depth > 8) {
                std::uint16_t const* src = pic.plane<std::uint16_t>(plane) + static_cast<std::size_t>(row) * static_cast<std::size_t>(p.stride);
                std::copy(src, src + p.width, line);
            } else {
                std::uint8_t const* src = pic.plane<std::uint8_t>(plane) + static_cast<std::size_t>(row) * static_cast<std::size_t>(p.stride);
                std::copy(src, src + p.width, line);
            }
        }
    };
    copy(0, planar.y);
    copy(1, planar.cb);
    copy(2, planar.cr);
    out.planar = std::move(planar);
    return out;
}

}

std::unique_ptr<Vp9Accelerator> open_software_vp9(long long max_pixels, int threads)
{
    return std::make_unique<SoftwareVp9>(max_pixels, threads);
}

}
