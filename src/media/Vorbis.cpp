#include "media/Vorbis.h"

#include "media/VorbisData.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <numbers>

namespace sashfold::media {

namespace {

// Bits least significant first, as Vorbis packs them (§2.1.4); past the
// end, zeros and a flag (§4.3.1: a packet that ends early is padded with
// zeros, and what it ran out on is taken as absent).
class Bits {
public:
    explicit Bits(std::span<std::uint8_t const> bytes)
        : m_data(bytes.data())
        , m_size(bytes.size())
    {
    }
    std::uint32_t read(int count)
    {
        if (count <= 0)
            return 0;
        if (count > 32)
            count = 32;
        fill(count);
        std::uint32_t const value = static_cast<std::uint32_t>(m_cache & ((std::uint64_t(1) << count) - 1));
        m_cache >>= count;
        m_cached -= count;
        return value;
    }
    bool bit() { return read(1) != 0; }
    bool overrun() const { return m_overrun; }

private:
    void fill(int need)
    {
        while (m_cached < need) {
            std::uint64_t byte = 0;
            if (m_at < m_size)
                byte = m_data[m_at];
            else
                m_overrun = true;
            ++m_at;
            m_cache |= byte << m_cached;
            m_cached += 8;
        }
    }
    std::uint8_t const* m_data;
    std::size_t m_size;
    std::size_t m_at = 0;
    std::uint64_t m_cache = 0;
    int m_cached = 0;
    bool m_overrun = false;
};

int ilog(std::uint32_t v)
{
    int r = 0;
    while (v) {
        ++r;
        v >>= 1;
    }
    return r;
}

// float32_unpack (§9.2.2).
float unpack_float(std::uint32_t x)
{
    double mantissa = x & 0x1FFFFF;
    int const exponent = static_cast<int>((x & 0x7FE00000) >> 21);
    if (x & 0x80000000)
        mantissa = -mantissa;
    return static_cast<float>(std::ldexp(mantissa, exponent - 788));
}

// lookup1_values (§9.2.3): the largest r with r^dimensions at most entries.
int lookup1_values(int entries, int dimensions)
{
    int r = static_cast<int>(std::floor(std::exp(std::log(static_cast<double>(entries)) / dimensions)));
    while (std::pow(r + 1, dimensions) <= entries)
        ++r;
    while (r > 0 && std::pow(r, dimensions) > entries)
        --r;
    return r;
}

struct Codebook {
    int dimensions = 0;
    int entries = 0;
    std::vector<std::uint8_t> lengths; // 0: unused
    struct Node {
        std::int32_t child[2] = { 0, 0 }; // 0: none
        std::int32_t entry = -1; // a leaf
        bool full = false; // nothing more fits below
    };
    std::vector<Node> tree;
    int single_entry = -1;
    int lookup_type = 0;
    std::vector<float> vectors; // entries × dimensions, for a VQ book

    // §3.2.1: each used entry, in order, takes the lowest codeword of its
    // length that no entry before it holds, is a prefix of, or has as a
    // prefix — the leftmost free place at that depth of the tree.
    bool place(int node, int depth, int entry)
    {
        Node& here = tree[static_cast<std::size_t>(node)];
        if (here.entry >= 0 || here.full)
            return false;
        if (depth == 0) {
            if (here.child[0] || here.child[1])
                return false;
            here.entry = entry;
            here.full = true;
            return true;
        }
        for (int b = 0; b < 2; ++b) {
            if (!tree[static_cast<std::size_t>(node)].child[b]) {
                tree.push_back(Node {});
                tree[static_cast<std::size_t>(node)].child[b] = static_cast<std::int32_t>(tree.size() - 1);
            }
            int const next = tree[static_cast<std::size_t>(node)].child[b];
            if (place(next, depth - 1, entry)) {
                Node& again = tree[static_cast<std::size_t>(node)];
                again.full = again.child[0] && again.child[1] && tree[static_cast<std::size_t>(again.child[0])].full
                    && tree[static_cast<std::size_t>(again.child[1])].full;
                return true;
            }
        }
        return false;
    }

    bool build()
    {
        int used = 0;
        int last = -1;
        for (int i = 0; i < entries; ++i) {
            if (lengths[static_cast<std::size_t>(i)] > 0) {
                ++used;
                last = i;
            }
        }
        if (used == 1) {
            // The errata of 2015-02-26: one used entry, of length 1; a read
            // sinks a bit, whatever it is, and gives the entry.
            if (lengths[static_cast<std::size_t>(last)] != 1)
                return false;
            single_entry = last;
            return true;
        }
        tree.clear();
        tree.push_back(Node {});
        for (int i = 0; i < entries; ++i) {
            int const length = lengths[static_cast<std::size_t>(i)];
            if (length > 0 && !place(0, length, i))
                return false; // overfull
        }
        return true;
    }

    // A scalar context read: the entry; -1 for a codeword the tree has not
    // (an underfull book) or a packet that ran out.
    int decode(Bits& bits) const
    {
        if (single_entry >= 0) {
            bits.read(1);
            return single_entry;
        }
        if (tree.empty())
            return -1;
        int node = 0;
        for (int depth = 0; depth < 33; ++depth) {
            Node const& here = tree[static_cast<std::size_t>(node)];
            if (here.entry >= 0)
                return here.entry;
            int const next = here.child[bits.read(1)];
            if (next == 0 || bits.overrun())
                return -1;
            node = next;
        }
        return -1;
    }
    float const* vector(int entry) const { return vectors.data() + static_cast<std::size_t>(entry) * static_cast<std::size_t>(dimensions); }
};

struct Floor1 {
    std::vector<int> partition_class; // by partition
    int class_dimensions[16] = {};
    int class_subclasses[16] = {};
    int class_masterbook[16] = {};
    int subclass_books[16][8] = {};
    int multiplier = 1;
    std::vector<int> x; // the X list, in the order written
    std::vector<int> sorted; // indices of x in increasing order
    std::vector<int> low; // each value's low and high neighbor (§9.2.4, 9.2.5)
    std::vector<int> high;
};

struct Residue {
    int type = 0;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
    std::uint32_t partition_size = 1;
    int classifications = 1;
    int classbook = 0;
    int books[64][8] = {};
};

struct Mapping {
    int submaps = 1;
    std::vector<std::pair<int, int>> coupling; // magnitude, angle
    std::vector<int> mux; // by channel
    int submap_floor[16] = {};
    int submap_residue[16] = {};
};

struct Mode {
    bool long_block = false;
    int mapping = 0;
};

} // namespace

struct VorbisDecoder::Setup {
    int stage = 0; // headers read
    int channels = 0;
    int rate = 0;
    int block[2] = { 0, 0 };
    std::vector<Codebook> books;
    std::vector<int> floor_type;
    std::vector<Floor1> floors;
    std::vector<Residue> residues;
    std::vector<Mapping> mappings;
    std::vector<Mode> modes;
    std::unique_ptr<FastImdct> imdct[2];
    std::vector<float> slope[2]; // the rising half of each block size's window
};

namespace {

bool read_codebook(Bits& b, Codebook& book)
{
    if (b.read(24) != 0x564342)
        return false;
    book.dimensions = static_cast<int>(b.read(16));
    book.entries = static_cast<int>(b.read(24));
    if (book.entries <= 0 || book.dimensions <= 0 || book.entries > (1 << 24))
        return false;
    book.lengths.assign(static_cast<std::size_t>(book.entries), 0);
    if (b.bit()) {
        // Ordered: runs of increasing lengths.
        int entry = 0;
        int length = static_cast<int>(b.read(5)) + 1;
        while (entry < book.entries) {
            int const count = static_cast<int>(b.read(ilog(static_cast<std::uint32_t>(book.entries - entry))));
            if (entry + count > book.entries || length > 32)
                return false;
            for (int i = 0; i < count; ++i)
                book.lengths[static_cast<std::size_t>(entry++)] = static_cast<std::uint8_t>(length);
            ++length;
            if (b.overrun())
                return false;
        }
    } else {
        bool const sparse = b.bit();
        for (int i = 0; i < book.entries; ++i) {
            if (!sparse || b.bit())
                book.lengths[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(b.read(5) + 1);
        }
    }
    book.lookup_type = static_cast<int>(b.read(4));
    if (book.lookup_type > 2)
        return false;
    if (book.lookup_type > 0) {
        float const minimum = unpack_float(b.read(32));
        float const delta = unpack_float(b.read(32));
        int const value_bits = static_cast<int>(b.read(4)) + 1;
        bool const sequence = b.bit();
        std::size_t const lookup = book.lookup_type == 1 ? static_cast<std::size_t>(lookup1_values(book.entries, book.dimensions))
                                                         : static_cast<std::size_t>(book.entries) * static_cast<std::size_t>(book.dimensions);
        if (lookup > (1u << 24))
            return false;
        std::vector<std::uint32_t> multiplicands(lookup);
        for (std::uint32_t& m : multiplicands)
            m = b.read(value_bits);
        if (b.overrun())
            return false;
        // Every entry's vector worked out now (§3.2.2): a lattice (type 1)
        // or a list (type 2), the values running sums where `sequence`.
        if (static_cast<std::size_t>(book.entries) * static_cast<std::size_t>(book.dimensions) > (1u << 24))
            return false;
        book.vectors.assign(static_cast<std::size_t>(book.entries) * static_cast<std::size_t>(book.dimensions), 0.0f);
        for (int entry = 0; entry < book.entries; ++entry) {
            float last = 0;
            std::size_t divisor = 1;
            for (int d = 0; d < book.dimensions; ++d) {
                std::size_t const offset = book.lookup_type == 1 ? (static_cast<std::size_t>(entry) / divisor) % lookup
                                                                 : static_cast<std::size_t>(entry) * static_cast<std::size_t>(book.dimensions) + static_cast<std::size_t>(d);
                float const value = static_cast<float>(multiplicands[offset]) * delta + minimum + last;
                if (sequence)
                    last = value;
                book.vectors[static_cast<std::size_t>(entry) * static_cast<std::size_t>(book.dimensions) + static_cast<std::size_t>(d)] = value;
                if (book.lookup_type == 1)
                    divisor *= lookup;
            }
        }
    }
    return !b.overrun() && book.build();
}

bool read_floor1(Bits& b, Floor1& floor, int books)
{
    int const partitions = static_cast<int>(b.read(5));
    int max_class = -1;
    floor.partition_class.resize(static_cast<std::size_t>(partitions));
    for (int& c : floor.partition_class) {
        c = static_cast<int>(b.read(4));
        max_class = std::max(max_class, c);
    }
    for (int c = 0; c <= max_class; ++c) {
        floor.class_dimensions[c] = static_cast<int>(b.read(3)) + 1;
        floor.class_subclasses[c] = static_cast<int>(b.read(2));
        if (floor.class_subclasses[c]) {
            floor.class_masterbook[c] = static_cast<int>(b.read(8));
            if (floor.class_masterbook[c] >= books)
                return false;
        }
        for (int s = 0; s < (1 << floor.class_subclasses[c]); ++s) {
            floor.subclass_books[c][s] = static_cast<int>(b.read(8)) - 1;
            if (floor.subclass_books[c][s] >= books)
                return false;
        }
    }
    floor.multiplier = static_cast<int>(b.read(2)) + 1;
    int const range_bits = static_cast<int>(b.read(4));
    floor.x = { 0, 1 << range_bits };
    for (int p = 0; p < partitions; ++p) {
        int const c = floor.partition_class[static_cast<std::size_t>(p)];
        for (int d = 0; d < floor.class_dimensions[c]; ++d)
            floor.x.push_back(static_cast<int>(b.read(range_bits)));
    }
    if (floor.x.size() > 65 || b.overrun())
        return false;
    // The X values must be unique (§7.2.2).
    std::vector<int> seen = floor.x;
    std::sort(seen.begin(), seen.end());
    if (std::adjacent_find(seen.begin(), seen.end()) != seen.end())
        return false;
    std::size_t const n = floor.x.size();
    floor.sorted.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        floor.sorted[i] = static_cast<int>(i);
    std::sort(floor.sorted.begin(), floor.sorted.end(), [&](int a, int c) { return floor.x[static_cast<std::size_t>(a)] < floor.x[static_cast<std::size_t>(c)]; });
    floor.low.assign(n, 0);
    floor.high.assign(n, 1);
    for (std::size_t i = 2; i < n; ++i) {
        int low = 0, high = 1;
        int low_x = -1, high_x = 1 << 30;
        for (std::size_t j = 0; j < i; ++j) {
            int const xj = floor.x[j];
            if (xj < floor.x[i] && xj > low_x) {
                low_x = xj;
                low = static_cast<int>(j);
            }
            if (xj > floor.x[i] && xj < high_x) {
                high_x = xj;
                high = static_cast<int>(j);
            }
        }
        floor.low[i] = low;
        floor.high[i] = high;
    }
    return true;
}

bool read_residue(Bits& b, Residue& residue, int books)
{
    residue.begin = b.read(24);
    residue.end = b.read(24);
    residue.partition_size = b.read(24) + 1;
    residue.classifications = static_cast<int>(b.read(6)) + 1;
    residue.classbook = static_cast<int>(b.read(8));
    if (residue.classbook >= books)
        return false;
    int cascade[64] = {};
    for (int c = 0; c < residue.classifications; ++c) {
        int low = static_cast<int>(b.read(3));
        int high = b.bit() ? static_cast<int>(b.read(5)) : 0;
        cascade[c] = high * 8 + low;
    }
    for (int c = 0; c < residue.classifications; ++c) {
        for (int pass = 0; pass < 8; ++pass) {
            residue.books[c][pass] = (cascade[c] >> pass) & 1 ? static_cast<int>(b.read(8)) : -1;
            if (residue.books[c][pass] >= books)
                return false;
        }
    }
    return !b.overrun();
}

// render_point (§9.2.6) and render_line (§9.2.7).
int render_point(int x0, int y0, int x1, int y1, int x)
{
    int const dy = y1 - y0;
    int const adx = x1 - x0;
    int const err = std::abs(dy) * (x - x0);
    int const off = adx == 0 ? 0 : err / adx;
    return dy < 0 ? y0 - off : y0 + off;
}

void render_line(int x0, int y0, int x1, int y1, int* v, int n)
{
    int const dy = y1 - y0;
    int const adx = x1 - x0;
    if (adx <= 0)
        return;
    int ady = std::abs(dy);
    int const base = dy / adx;
    int x = x0;
    int y = y0;
    int err = 0;
    int const sy = dy < 0 ? base - 1 : base + 1;
    ady -= std::abs(base) * adx;
    if (x < n)
        v[x] = y;
    for (x = x0 + 1; x < x1 && x < n; ++x) {
        err += ady;
        if (err >= adx) {
            err -= adx;
            y += sy;
        } else {
            y += base;
        }
        v[x] = y;
    }
}

} // namespace

VorbisDecoder::VorbisDecoder()
    : m_setup(std::make_unique<Setup>())
{
}
VorbisDecoder::~VorbisDecoder() = default;
VorbisDecoder::VorbisDecoder(VorbisDecoder&&) noexcept = default;
VorbisDecoder& VorbisDecoder::operator=(VorbisDecoder&&) noexcept = default;

bool VorbisDecoder::ready() const { return m_setup && m_setup->stage == 3; }
int VorbisDecoder::channels() const { return m_setup->channels; }
int VorbisDecoder::sample_rate() const { return m_setup->rate; }
int VorbisDecoder::short_block() const { return m_setup->block[0]; }
int VorbisDecoder::long_block() const { return m_setup->block[1]; }

bool VorbisDecoder::header(std::span<std::uint8_t const> packet)
{
    Setup& s = *m_setup;
    if (packet.size() < 7 || std::memcmp(packet.data() + 1, "vorbis", 6) != 0)
        return false;
    int const type = packet[0];
    Bits b(packet.subspan(7));
    if (type == 1 && s.stage == 0) {
        // Identification (§4.2.2).
        if (b.read(32) != 0)
            return false;
        s.channels = static_cast<int>(b.read(8));
        s.rate = static_cast<int>(b.read(32));
        b.read(32);
        b.read(32);
        b.read(32);
        s.block[0] = 1 << b.read(4);
        s.block[1] = 1 << b.read(4);
        if (s.channels == 0 || s.rate <= 0 || s.block[0] < 64 || s.block[1] > 8192 || s.block[0] > s.block[1] || !b.bit())
            return false;
        s.stage = 1;
        return true;
    }
    if (type == 3 && s.stage == 1) {
        s.stage = 2; // the comments: nothing here reads them
        return true;
    }
    if (type != 5 || s.stage != 2)
        return false;
    // Setup (§4.2.4).
    int const book_count = static_cast<int>(b.read(8)) + 1;
    s.books.resize(static_cast<std::size_t>(book_count));
    for (Codebook& book : s.books)
        if (!read_codebook(b, book))
            return false;
    int const times = static_cast<int>(b.read(6)) + 1;
    for (int i = 0; i < times; ++i)
        if (b.read(16) != 0)
            return false;
    int const floor_count = static_cast<int>(b.read(6)) + 1;
    s.floor_type.resize(static_cast<std::size_t>(floor_count));
    s.floors.resize(static_cast<std::size_t>(floor_count));
    for (int i = 0; i < floor_count; ++i) {
        int const floor_type = static_cast<int>(b.read(16));
        s.floor_type[static_cast<std::size_t>(i)] = floor_type;
        if (floor_type == 1) {
            if (!read_floor1(b, s.floors[static_cast<std::size_t>(i)], book_count))
                return false;
        } else if (floor_type == 0) {
            // Floor 0's setup, read past: its packets decode to silence.
            b.read(8);
            b.read(16);
            b.read(16);
            b.read(6);
            b.read(8);
            int const books = static_cast<int>(b.read(4)) + 1;
            for (int k = 0; k < books; ++k)
                b.read(8);
        } else {
            return false;
        }
    }
    int const residue_count = static_cast<int>(b.read(6)) + 1;
    s.residues.resize(static_cast<std::size_t>(residue_count));
    for (Residue& residue : s.residues) {
        residue.type = static_cast<int>(b.read(16));
        if (residue.type > 2 || !read_residue(b, residue, book_count))
            return false;
    }
    int const mapping_count = static_cast<int>(b.read(6)) + 1;
    s.mappings.resize(static_cast<std::size_t>(mapping_count));
    for (Mapping& mapping : s.mappings) {
        if (b.read(16) != 0)
            return false;
        mapping.submaps = b.bit() ? static_cast<int>(b.read(4)) + 1 : 1;
        if (b.bit()) {
            int const steps = static_cast<int>(b.read(8)) + 1;
            int const width = ilog(static_cast<std::uint32_t>(s.channels - 1));
            for (int i = 0; i < steps; ++i) {
                int const magnitude = static_cast<int>(b.read(width));
                int const angle = static_cast<int>(b.read(width));
                if (magnitude == angle || magnitude >= s.channels || angle >= s.channels)
                    return false;
                mapping.coupling.emplace_back(magnitude, angle);
            }
        }
        if (b.read(2) != 0)
            return false;
        mapping.mux.assign(static_cast<std::size_t>(s.channels), 0);
        if (mapping.submaps > 1) {
            for (int& m : mapping.mux) {
                m = static_cast<int>(b.read(4));
                if (m >= mapping.submaps)
                    return false;
            }
        }
        for (int i = 0; i < mapping.submaps; ++i) {
            b.read(8);
            mapping.submap_floor[i] = static_cast<int>(b.read(8));
            mapping.submap_residue[i] = static_cast<int>(b.read(8));
            if (mapping.submap_floor[i] >= floor_count || mapping.submap_residue[i] >= residue_count)
                return false;
        }
    }
    int const mode_count = static_cast<int>(b.read(6)) + 1;
    s.modes.resize(static_cast<std::size_t>(mode_count));
    for (Mode& mode : s.modes) {
        mode.long_block = b.bit();
        if (b.read(16) != 0 || b.read(16) != 0)
            return false;
        mode.mapping = static_cast<int>(b.read(8));
        if (mode.mapping >= mapping_count)
            return false;
    }
    if (!b.bit() || b.overrun())
        return false;
    // The transforms, and each block size's window slope (§4.3.1): a
    // power-sine, sin(π/2 · sin²(...)), over its half.
    for (int k = 0; k < 2; ++k) {
        int const n = s.block[k];
        s.imdct[k] = std::make_unique<FastImdct>(n, 1.0f);
        s.slope[k].resize(static_cast<std::size_t>(n / 2));
        for (int i = 0; i < n / 2; ++i) {
            double const inner = std::sin((i + 0.5) / (n / 2) * std::numbers::pi / 2);
            s.slope[k][static_cast<std::size_t>(i)] = static_cast<float>(std::sin(std::numbers::pi / 2 * inner * inner));
        }
    }
    m_overlap.assign(static_cast<std::size_t>(s.channels), {});
    s.stage = 3;
    return true;
}

void VorbisDecoder::reset()
{
    m_previous_block = 0;
    m_previous_for_count = 0;
    for (auto& o : m_overlap)
        o.clear();
}

int VorbisDecoder::packet_samples(std::span<std::uint8_t const> packet)
{
    Setup const& s = *m_setup;
    if (!ready() || packet.empty() || (packet[0] & 1))
        return 0;
    Bits b(packet);
    b.read(1);
    int const mode = static_cast<int>(b.read(ilog(static_cast<std::uint32_t>(s.modes.size() - 1))));
    if (mode >= static_cast<int>(s.modes.size()))
        return 0;
    int const n = s.block[s.modes[static_cast<std::size_t>(mode)].long_block ? 1 : 0];
    int const before = m_previous_for_count;
    m_previous_for_count = n;
    return before == 0 ? 0 : before / 4 + n / 4;
}

VorbisDecoder::Result VorbisDecoder::decode(std::span<std::uint8_t const> packet, std::vector<float>& out)
{
    Result result;
    if (!ready() || packet.empty())
        return result;
    Setup const& s = *m_setup;
    Bits b(packet);
    if (b.bit())
        return result; // not an audio packet
    int const mode_number = static_cast<int>(b.read(ilog(static_cast<std::uint32_t>(s.modes.size() - 1))));
    if (mode_number >= static_cast<int>(s.modes.size()))
        return result;
    Mode const& mode = s.modes[static_cast<std::size_t>(mode_number)];
    int const n = s.block[mode.long_block ? 1 : 0];
    int const half = n / 2;
    bool previous_long = true, next_long = true;
    if (mode.long_block) {
        previous_long = b.bit();
        next_long = b.bit();
    }
    result.block = n;
    Mapping const& mapping = s.mappings[static_cast<std::size_t>(mode.mapping)];
    int const channels = s.channels;

    // The floors (§4.3.2): each channel's curve, or none (unused).
    std::vector<std::vector<float>> floor_curve(static_cast<std::size_t>(channels));
    std::vector<bool> no_residue(static_cast<std::size_t>(channels), false);
    std::vector<int> curve(static_cast<std::size_t>(half));
    for (int ch = 0; ch < channels; ++ch) {
        int const submap = mapping.mux[static_cast<std::size_t>(ch)];
        int const floor_number = mapping.submap_floor[submap];
        if (s.floor_type[static_cast<std::size_t>(floor_number)] != 1) {
            no_residue[static_cast<std::size_t>(ch)] = true;
            continue;
        }
        Floor1 const& floor = s.floors[static_cast<std::size_t>(floor_number)];
        if (!b.bit()) {
            no_residue[static_cast<std::size_t>(ch)] = true;
            continue;
        }
        static constexpr int ranges[4] = { 256, 128, 86, 64 };
        int const range = ranges[floor.multiplier - 1];
        std::size_t const count = floor.x.size();
        std::vector<int> y(count, 0);
        y[0] = static_cast<int>(b.read(ilog(static_cast<std::uint32_t>(range - 1))));
        y[1] = static_cast<int>(b.read(ilog(static_cast<std::uint32_t>(range - 1))));
        std::size_t offset = 2;
        bool broken = false;
        for (int c : floor.partition_class) {
            int const dimensions = floor.class_dimensions[c];
            int const cbits = floor.class_subclasses[c];
            int const csub = (1 << cbits) - 1;
            int cval = 0;
            if (cbits > 0) {
                cval = s.books[static_cast<std::size_t>(floor.class_masterbook[c])].decode(b);
                if (cval < 0)
                    broken = true;
            }
            for (int d = 0; d < dimensions && offset < count; ++d) {
                int const book = floor.subclass_books[c][cval & csub];
                cval >>= cbits;
                if (book >= 0) {
                    int const v = s.books[static_cast<std::size_t>(book)].decode(b);
                    if (v < 0)
                        broken = true;
                    y[offset] = std::max(v, 0);
                } else {
                    y[offset] = 0;
                }
                ++offset;
            }
        }
        if (broken || b.overrun()) {
            // A packet that ran out mid-floor: the channel is silent (§4.3.1).
            no_residue[static_cast<std::size_t>(ch)] = true;
            continue;
        }
        // Amplitude synthesis (§7.2.4, step 1).
        std::vector<int> final_y(count);
        std::vector<bool> step2(count, false);
        step2[0] = step2[1] = true;
        final_y[0] = y[0];
        final_y[1] = y[1];
        for (std::size_t i = 2; i < count; ++i) {
            int const lo = floor.low[i];
            int const hi = floor.high[i];
            int const predicted = render_point(floor.x[static_cast<std::size_t>(lo)], final_y[static_cast<std::size_t>(lo)],
                floor.x[static_cast<std::size_t>(hi)], final_y[static_cast<std::size_t>(hi)], floor.x[i]);
            int const value = y[i];
            int const highroom = range - predicted;
            int const lowroom = predicted;
            int const room = (highroom < lowroom ? highroom : lowroom) * 2;
            if (value != 0) {
                step2[static_cast<std::size_t>(lo)] = true;
                step2[static_cast<std::size_t>(hi)] = true;
                step2[i] = true;
                if (value >= room)
                    final_y[i] = highroom > lowroom ? value - lowroom + predicted : predicted - value + highroom - 1;
                else
                    final_y[i] = (value & 1) ? predicted - (value + 1) / 2 : predicted + value / 2;
            } else {
                final_y[i] = predicted;
            }
        }
        // Curve synthesis (step 2): lines between the points in order of X.
        std::fill(curve.begin(), curve.end(), 0);
        int lx = 0, hx = 0;
        int ly = final_y[static_cast<std::size_t>(floor.sorted[0])] * floor.multiplier;
        int hy = ly;
        for (std::size_t k = 1; k < count; ++k) {
            int const i = floor.sorted[k];
            if (step2[static_cast<std::size_t>(i)]) {
                hy = final_y[static_cast<std::size_t>(i)] * floor.multiplier;
                hx = floor.x[static_cast<std::size_t>(i)];
                render_line(lx, ly, hx, hy, curve.data(), half);
                lx = hx;
                ly = hy;
            }
        }
        if (hx < half)
            render_line(hx, hy, half, hy, curve.data(), half);
        auto& f = floor_curve[static_cast<std::size_t>(ch)];
        f.resize(static_cast<std::size_t>(half));
        for (int i = 0; i < half; ++i)
            f[static_cast<std::size_t>(i)] = vorbis_data::floor1_inverse_db[std::clamp(curve[static_cast<std::size_t>(i)], 0, 255)];
    }
    // A coupled pair is decoded together when either half has a floor.
    for (auto const& [magnitude, angle] : mapping.coupling) {
        if (!no_residue[static_cast<std::size_t>(magnitude)] || !no_residue[static_cast<std::size_t>(angle)]) {
            no_residue[static_cast<std::size_t>(magnitude)] = false;
            no_residue[static_cast<std::size_t>(angle)] = false;
        }
    }

    // The residues by submap (§8).
    std::vector<std::vector<float>> spectrum(static_cast<std::size_t>(channels), std::vector<float>(static_cast<std::size_t>(half), 0.0f));
    for (int submap = 0; submap < mapping.submaps; ++submap) {
        std::vector<int> members;
        for (int ch = 0; ch < channels; ++ch)
            if (mapping.mux[static_cast<std::size_t>(ch)] == submap)
                members.push_back(ch);
        Residue const& residue = s.residues[static_cast<std::size_t>(mapping.submap_residue[submap])];
        Codebook const& classbook = s.books[static_cast<std::size_t>(residue.classbook)];
        int const vectors = residue.type == 2 ? 1 : static_cast<int>(members.size());
        std::size_t const size = residue.type == 2 ? static_cast<std::size_t>(half) * members.size() : static_cast<std::size_t>(half);
        std::vector<std::vector<float>> v(static_cast<std::size_t>(vectors), std::vector<float>(size, 0.0f));
        std::vector<bool> skip(static_cast<std::size_t>(vectors), false);
        if (residue.type == 2) {
            bool all = true;
            for (int ch : members)
                all = all && no_residue[static_cast<std::size_t>(ch)];
            skip[0] = all;
        } else {
            for (std::size_t j = 0; j < members.size(); ++j)
                skip[j] = no_residue[static_cast<std::size_t>(members[j])];
        }
        std::size_t const limit_begin = std::min<std::size_t>(residue.begin, size);
        std::size_t const limit_end = std::min<std::size_t>(residue.end, size);
        std::size_t const psize = residue.partition_size;
        std::size_t const to_read = limit_end > limit_begin ? (limit_end - limit_begin) / psize : 0;
        int const per_word = classbook.dimensions;
        std::vector<std::vector<int>> classes(static_cast<std::size_t>(vectors), std::vector<int>(to_read + static_cast<std::size_t>(per_word), 0));
        bool done = to_read == 0 || std::all_of(skip.begin(), skip.end(), [](bool k) { return k; });
        for (int pass = 0; pass < 8 && !done; ++pass) {
            std::size_t partition = 0;
            while (partition < to_read && !done) {
                if (pass == 0) {
                    for (int j = 0; j < vectors; ++j) {
                        if (skip[static_cast<std::size_t>(j)])
                            continue;
                        int temp = classbook.decode(b);
                        if (temp < 0) {
                            done = true;
                            break;
                        }
                        for (int i = per_word - 1; i >= 0; --i) {
                            classes[static_cast<std::size_t>(j)][partition + static_cast<std::size_t>(i)] = temp % residue.classifications;
                            temp /= residue.classifications;
                        }
                    }
                }
                for (int i = 0; i < per_word && partition < to_read && !done; ++i, ++partition) {
                    for (int j = 0; j < vectors && !done; ++j) {
                        if (skip[static_cast<std::size_t>(j)])
                            continue;
                        int const book_number = residue.books[classes[static_cast<std::size_t>(j)][partition]][pass];
                        if (book_number < 0)
                            continue;
                        Codebook const& book = s.books[static_cast<std::size_t>(book_number)];
                        if (book.vectors.empty()) {
                            done = true;
                            break;
                        }
                        float* target = v[static_cast<std::size_t>(j)].data() + limit_begin + partition * psize;
                        int const dims = book.dimensions;
                        if (residue.type == 0) {
                            std::size_t const step = psize / static_cast<std::size_t>(dims);
                            for (std::size_t k = 0; k < step; ++k) {
                                int const entry = book.decode(b);
                                if (entry < 0) {
                                    done = true;
                                    break;
                                }
                                float const* values = book.vector(entry);
                                for (int d = 0; d < dims; ++d)
                                    target[k + static_cast<std::size_t>(d) * step] += values[d];
                            }
                        } else {
                            for (std::size_t k = 0; k < psize;) {
                                int const entry = book.decode(b);
                                if (entry < 0) {
                                    done = true;
                                    break;
                                }
                                float const* values = book.vector(entry);
                                for (int d = 0; d < dims && k < psize; ++d)
                                    target[k++] += values[d];
                            }
                        }
                    }
                }
            }
        }
        // Into the channels' spectra (type 2 interleaved them).
        if (residue.type == 2) {
            std::size_t const width = members.size();
            for (std::size_t i = 0; i < static_cast<std::size_t>(half); ++i)
                for (std::size_t j = 0; j < width; ++j)
                    spectrum[static_cast<std::size_t>(members[j])][i] = v[0][i * width + j];
        } else {
            for (std::size_t j = 0; j < members.size(); ++j)
                spectrum[static_cast<std::size_t>(members[j])] = std::move(v[j]);
        }
    }
    // Inverse coupling (§4.3.5), the steps in reverse.
    for (auto it = mapping.coupling.rbegin(); it != mapping.coupling.rend(); ++it) {
        float* m = spectrum[static_cast<std::size_t>(it->first)].data();
        float* a = spectrum[static_cast<std::size_t>(it->second)].data();
        for (int i = 0; i < half; ++i) {
            float const mag = m[i];
            float const ang = a[i];
            if (mag > 0) {
                if (ang > 0) {
                    a[i] = mag - ang;
                } else {
                    a[i] = mag;
                    m[i] = mag + ang;
                }
            } else {
                if (ang > 0) {
                    a[i] = mag + ang;
                } else {
                    a[i] = mag;
                    m[i] = mag - ang;
                }
            }
        }
    }
    // The floor applied, the inverse MDCT, the window (§4.3.6–4.3.8).
    int const previous = m_previous_block;
    std::vector<float> time(static_cast<std::size_t>(n));
    int const short_n = s.block[0];
    // The window's two slopes: a long block beside a short one takes the
    // short slope, centred where the long one's would be.
    int const left_n = mode.long_block && !previous_long ? short_n : n;
    int const right_n = mode.long_block && !next_long ? short_n : n;
    int const left_start = n / 4 - left_n / 4;
    int const right_start = 3 * n / 4 - right_n / 4;
    std::vector<float> const& left_slope = s.slope[left_n == n && mode.long_block ? 1 : 0];
    std::vector<float> const& right_slope = s.slope[right_n == n && mode.long_block ? 1 : 0];
    std::size_t const start = out.size();
    int produced = 0;
    if (previous > 0)
        produced = previous / 4 + n / 4;
    out.resize(start + static_cast<std::size_t>(produced * channels), 0.0f);
    for (int ch = 0; ch < channels; ++ch) {
        std::vector<float>& x = spectrum[static_cast<std::size_t>(ch)];
        auto const& f = floor_curve[static_cast<std::size_t>(ch)];
        if (f.empty())
            std::fill(x.begin(), x.end(), 0.0f);
        else
            for (int i = 0; i < half; ++i)
                x[static_cast<std::size_t>(i)] *= f[static_cast<std::size_t>(i)];
        s.imdct[mode.long_block ? 1 : 0]->run(x.data(), time.data());
        for (int i = 0; i < n; ++i) {
            float w = 0;
            if (i < left_start)
                w = 0;
            else if (i < left_start + left_n / 2)
                w = left_slope[static_cast<std::size_t>(i - left_start)];
            else if (i < right_start)
                w = 1;
            else if (i < right_start + right_n / 2)
                w = right_slope[static_cast<std::size_t>(right_n / 2 - 1 - (i - right_start))];
            time[static_cast<std::size_t>(i)] *= w;
        }
        // The overlap with the block before (§4.3.8): from the centre of its
        // window to the centre of this one.
        std::vector<float>& lap = m_overlap[static_cast<std::size_t>(ch)];
        if (previous > 0) {
            int const pl = previous / 2;
            int const cl = half;
            float* o = out.data() + start + static_cast<std::size_t>(ch);
            int k = 0;
            if (pl > cl) {
                int const lead = (pl - cl) / 2;
                for (int i = 0; i < lead; ++i, ++k)
                    o[static_cast<std::size_t>(k * channels)] = lap[static_cast<std::size_t>(i)];
                for (int i = 0; i < cl; ++i, ++k)
                    o[static_cast<std::size_t>(k * channels)] = lap[static_cast<std::size_t>(lead + i)] + time[static_cast<std::size_t>(i)];
            } else {
                int const lead = (cl - pl) / 2;
                for (int i = 0; i < pl; ++i, ++k)
                    o[static_cast<std::size_t>(k * channels)] = lap[static_cast<std::size_t>(i)] + time[static_cast<std::size_t>(lead + i)];
                for (int i = lead + pl; i < cl; ++i, ++k)
                    o[static_cast<std::size_t>(k * channels)] = time[static_cast<std::size_t>(i)];
            }
        }
        lap.assign(time.begin() + half, time.end());
    }
    m_previous_block = n;
    // A packet that ran out early still decodes: what it lacked is taken
    // as zero (§4.3.1), as every decoder plays it.
    result.ok = true;
    result.frames = produced;
    return result;
}

// §4.3.9: 3 L C R; 4 FL FR BL BR; 5 FL C FR BL BR; 6 FL C FR BL BR LFE;
// 7 FL C FR SL SR BC LFE; 8 FL C FR SL SR BL BR LFE. WAVE's order for 7
// is FL FR C LFE BC SL SR (the back centre where WAVE's back left would be).
int const wave_from_vorbis[9][8] = {
    { -1, -1, -1, -1, -1, -1, -1, -1 },
    { 0, -1, -1, -1, -1, -1, -1, -1 },
    { 0, 1, -1, -1, -1, -1, -1, -1 },
    { 0, 2, 1, -1, -1, -1, -1, -1 },
    { 0, 1, 2, 3, -1, -1, -1, -1 },
    { 0, 2, 1, 3, 4, -1, -1, -1 },
    { 0, 2, 1, 5, 3, 4, -1, -1 },
    { 0, 2, 1, 6, 5, 3, 4, -1 },
    { 0, 2, 1, 7, 5, 6, 3, 4 },
};

void vorbis_to_wave_order(float* samples, int channels, std::size_t frames)
{
    if (channels < 3 || channels > 8)
        return;
    float frame[8];
    for (std::size_t i = 0; i < frames; ++i) {
        float* s = samples + i * static_cast<std::size_t>(channels);
        std::memcpy(frame, s, sizeof(float) * static_cast<std::size_t>(channels));
        for (int c = 0; c < channels; ++c)
            s[c] = frame[wave_from_vorbis[channels][c]];
    }
}

std::optional<std::vector<std::vector<std::uint8_t>>> split_xiph_laced(std::span<std::uint8_t const> c)
{
    if (c.empty())
        return std::nullopt;
    std::size_t const count = static_cast<std::size_t>(c[0]) + 1;
    std::size_t at = 1;
    std::vector<std::size_t> sizes;
    for (std::size_t i = 0; i + 1 < count; ++i) {
        std::size_t size = 0;
        while (at < c.size() && c[at] == 255) {
            size += 255;
            ++at;
        }
        if (at >= c.size())
            return std::nullopt;
        size += c[at++];
        sizes.push_back(size);
    }
    std::vector<std::vector<std::uint8_t>> packets;
    for (std::size_t size : sizes) {
        if (at + size > c.size())
            return std::nullopt;
        packets.emplace_back(c.begin() + static_cast<std::ptrdiff_t>(at), c.begin() + static_cast<std::ptrdiff_t>(at + size));
        at += size;
    }
    packets.emplace_back(c.begin() + static_cast<std::ptrdiff_t>(at), c.end());
    return packets;
}

std::vector<std::uint8_t> join_xiph_laced(std::vector<std::vector<std::uint8_t>> const& packets)
{
    std::vector<std::uint8_t> out;
    if (packets.empty())
        return out;
    out.push_back(static_cast<std::uint8_t>(packets.size() - 1));
    for (std::size_t i = 0; i + 1 < packets.size(); ++i) {
        std::size_t size = packets[i].size();
        while (size >= 255) {
            out.push_back(255);
            size -= 255;
        }
        out.push_back(static_cast<std::uint8_t>(size));
    }
    for (auto const& p : packets)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

}
