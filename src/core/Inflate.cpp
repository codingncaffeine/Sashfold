#include "core/Inflate.h"

#include <algorithm>
#include <array>

namespace sashfold {

namespace {

struct BitReader {
    std::vector<std::uint8_t> const& data;
    std::size_t byte = 0;
    int bit = 0;
    bool overrun = false;

    unsigned take(int count) // data elements, LSB-first
    {
        unsigned value = 0;
        for (int i = 0; i < count; ++i) {
            if (byte >= data.size()) {
                overrun = true;
                return value;
            }
            value |= static_cast<unsigned>((data[byte] >> bit) & 1u) << i;
            if (++bit == 8) {
                bit = 0;
                ++byte;
            }
        }
        return value;
    }

    void align()
    {
        if (bit != 0) {
            bit = 0;
            ++byte;
        }
    }
};

// A canonical Huffman decoder built from code lengths (RFC 1951 §3.2.2):
// counts per length + first-code offsets, walked bit by bit.
struct HuffmanTable {
    std::array<std::uint16_t, 16> count {}; // codes of each length 1..15
    std::vector<std::uint16_t> symbols; // sorted by (length, symbol)

    static std::optional<HuffmanTable> build(std::uint8_t const* lengths, std::size_t n)
    {
        HuffmanTable table;
        for (std::size_t i = 0; i < n; ++i)
            ++table.count[lengths[i]];
        table.count[0] = 0;
        // Reject over-subscribed codes. Incomplete codes are tolerated: their
        // unused patterns simply never decode, and a hostile stream that uses
        // one dies at the checksum.
        int left = 1;
        std::size_t total = 0;
        for (int length = 1; length <= 15; ++length) {
            left <<= 1;
            left -= table.count[static_cast<std::size_t>(length)];
            if (left < 0)
                return std::nullopt;
            total += table.count[static_cast<std::size_t>(length)];
        }
        std::array<std::uint16_t, 16> position {};
        for (int length = 1; length < 15; ++length)
            position[static_cast<std::size_t>(length + 1)]
                = static_cast<std::uint16_t>(position[static_cast<std::size_t>(length)]
                    + table.count[static_cast<std::size_t>(length)]);
        table.symbols.assign(total, 0);
        for (std::size_t symbol = 0; symbol < n; ++symbol) {
            if (lengths[symbol] != 0)
                table.symbols[position[lengths[symbol]]++] = static_cast<std::uint16_t>(symbol);
        }
        return table;
    }

    std::optional<unsigned> decode(BitReader& reader) const
    {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int length = 1; length <= 15; ++length) {
            code |= static_cast<int>(reader.take(1));
            if (reader.overrun)
                return std::nullopt;
            int const n = count[static_cast<std::size_t>(length)];
            if (code - first < n)
                return symbols[static_cast<std::size_t>(index + (code - first))];
            index += n;
            first = (first + n) << 1;
            code <<= 1;
        }
        return std::nullopt;
    }
};

constexpr unsigned length_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
constexpr int length_extra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4,
    4, 4, 4, 5, 5, 5, 5, 0 };
constexpr unsigned distance_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
constexpr int distance_extra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8,
    9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

bool inflate_block_body(BitReader& reader, HuffmanTable const& literals,
    HuffmanTable const& distances, std::vector<std::uint8_t>& out, std::size_t max_output)
{
    while (true) {
        std::optional<unsigned> const symbol = literals.decode(reader);
        if (!symbol)
            return false;
        if (*symbol < 256) {
            if (out.size() >= max_output)
                return false;
            out.push_back(static_cast<std::uint8_t>(*symbol));
            continue;
        }
        if (*symbol == 256)
            return true;
        unsigned const length_index = *symbol - 257;
        if (length_index >= 29)
            return false;
        unsigned const length
            = length_base[length_index] + reader.take(length_extra[length_index]);
        std::optional<unsigned> const distance_symbol = distances.decode(reader);
        if (!distance_symbol || *distance_symbol >= 30)
            return false;
        unsigned const distance
            = distance_base[*distance_symbol] + reader.take(distance_extra[*distance_symbol]);
        if (reader.overrun || distance > out.size())
            return false;
        if (out.size() + length > max_output)
            return false;
        for (unsigned i = 0; i < length; ++i)
            out.push_back(out[out.size() - distance]);
    }
}

std::optional<HuffmanTable> fixed_literal_table()
{
    std::array<std::uint8_t, 288> lengths {};
    for (std::size_t i = 0; i <= 143; ++i)
        lengths[i] = 8;
    for (std::size_t i = 144; i <= 255; ++i)
        lengths[i] = 9;
    for (std::size_t i = 256; i <= 279; ++i)
        lengths[i] = 7;
    for (std::size_t i = 280; i <= 287; ++i)
        lengths[i] = 8;
    return HuffmanTable::build(lengths.data(), lengths.size());
}

std::optional<HuffmanTable> fixed_distance_table()
{
    std::array<std::uint8_t, 30> lengths {};
    lengths.fill(5);
    return HuffmanTable::build(lengths.data(), lengths.size());
}

// What each byte does to a CRC-32.
std::array<std::uint32_t, 256> const& crc_table()
{
    static std::array<std::uint32_t, 256> const table = [] {
        std::array<std::uint32_t, 256> made {};
        for (std::uint32_t byte = 0; byte < 256; ++byte) {
            std::uint32_t crc = byte;
            for (int bit = 0; bit < 8; ++bit)
                crc = (crc & 1u) != 0 ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
            made[byte] = crc;
        }
        return made;
    }();
    return table;
}

// Where a block begins: in the data, and in what came of it.
struct BlockMark {
    std::size_t byte = 0;
    int bit = 0;
    std::size_t out = 0;
};

// Decodes into `out`: false on malformed input, on the cap, or when the
// input ends first — the reader says which (`overrun`), and `out` then
// holds every symbol decoded whole before it.
bool inflate_into(BitReader& reader, std::size_t max_output, std::vector<std::uint8_t>& out, BlockMark* mark = nullptr)
{
    while (true) {
        if (mark)
            *mark = { reader.byte, reader.bit, out.size() };
        unsigned const is_final = reader.take(1);
        unsigned const type = reader.take(2);
        if (reader.overrun)
            return false;

        if (type == 0) { // stored
            reader.align();
            if (reader.byte + 4 > reader.data.size()) {
                reader.overrun = true;
                return false;
            }
            unsigned const length = reader.data[reader.byte]
                | (static_cast<unsigned>(reader.data[reader.byte + 1]) << 8);
            unsigned const inverted = reader.data[reader.byte + 2]
                | (static_cast<unsigned>(reader.data[reader.byte + 3]) << 8);
            if ((length ^ inverted) != 0xFFFFu)
                return false;
            reader.byte += 4;
            if (reader.byte + length > reader.data.size()) {
                reader.overrun = true;
                return false;
            }
            if (out.size() + length > max_output)
                return false;
            out.insert(out.end(), reader.data.begin() + static_cast<std::ptrdiff_t>(reader.byte),
                reader.data.begin() + static_cast<std::ptrdiff_t>(reader.byte + length));
            reader.byte += length;
        } else if (type == 1) { // fixed Huffman
            static std::optional<HuffmanTable> const literals = fixed_literal_table();
            static std::optional<HuffmanTable> const distances = fixed_distance_table();
            if (!literals || !distances)
                return false;
            if (!inflate_block_body(reader, *literals, *distances, out, max_output))
                return false;
        } else if (type == 2) { // dynamic Huffman
            unsigned const hlit = reader.take(5) + 257;
            unsigned const hdist = reader.take(5) + 1;
            unsigned const hclen = reader.take(4) + 4;
            if (reader.overrun || hlit > 286 || hdist > 30)
                return false;
            static constexpr std::uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4,
                12, 3, 13, 2, 14, 1, 15 };
            std::array<std::uint8_t, 19> code_lengths {};
            for (unsigned i = 0; i < hclen; ++i)
                code_lengths[order[i]] = static_cast<std::uint8_t>(reader.take(3));
            if (reader.overrun)
                return false;
            std::optional<HuffmanTable> const length_table
                = HuffmanTable::build(code_lengths.data(), code_lengths.size());
            if (!length_table)
                return false;

            std::vector<std::uint8_t> lengths;
            lengths.reserve(hlit + hdist);
            while (lengths.size() < hlit + hdist) {
                std::optional<unsigned> const symbol = length_table->decode(reader);
                if (!symbol)
                    return false;
                if (*symbol < 16) {
                    lengths.push_back(static_cast<std::uint8_t>(*symbol));
                } else if (*symbol == 16) {
                    if (lengths.empty())
                        return false;
                    unsigned const repeat = 3 + reader.take(2);
                    lengths.insert(lengths.end(), repeat, lengths.back());
                } else if (*symbol == 17) {
                    unsigned const repeat = 3 + reader.take(3);
                    lengths.insert(lengths.end(), repeat, 0);
                } else {
                    unsigned const repeat = 11 + reader.take(7);
                    lengths.insert(lengths.end(), repeat, 0);
                }
                if (reader.overrun)
                    return false;
            }
            if (lengths.size() != hlit + hdist)
                return false;
            if (lengths[256] == 0)
                return false; // no end-of-block code
            std::optional<HuffmanTable> const literals
                = HuffmanTable::build(lengths.data(), hlit);
            std::optional<HuffmanTable> const distances
                = HuffmanTable::build(lengths.data() + hlit, hdist);
            if (!literals || !distances)
                return false;
            if (!inflate_block_body(reader, *literals, *distances, out, max_output))
                return false;
        } else {
            return false; // BTYPE == 3 is reserved
        }

        if (is_final)
            return true;
    }
}

std::optional<std::vector<std::uint8_t>> inflate_from(BitReader& reader, std::size_t max_output)
{
    std::vector<std::uint8_t> out;
    if (!inflate_into(reader, max_output, out))
        return std::nullopt;
    return out;
}

std::uint32_t adler32(std::vector<std::uint8_t> const& data)
{
    std::uint32_t a = 1;
    std::uint32_t b = 0;
    for (std::uint8_t const byte : data) {
        a = (a + byte) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

} // namespace

std::uint32_t crc32_of(std::vector<std::uint8_t> const& data)
{
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::uint8_t const byte : data)
        crc = crc_table()[(crc ^ byte) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

std::optional<std::vector<std::uint8_t>> inflate(std::vector<std::uint8_t> const& data,
    std::size_t max_output)
{
    BitReader reader { data, 0, 0, false };
    return inflate_from(reader, max_output);
}

std::optional<std::vector<std::uint8_t>> zlib_decompress(std::vector<std::uint8_t> const& data,
    std::size_t max_output)
{
    if (data.size() < 6)
        return std::nullopt;
    std::uint8_t const cmf = data[0];
    std::uint8_t const flg = data[1];
    if ((cmf & 0x0F) != 8) // compression method: deflate
        return std::nullopt;
    if ((static_cast<unsigned>(cmf) * 256 + flg) % 31 != 0)
        return std::nullopt;
    if (flg & 0x20) // FDICT: preset dictionaries are not used on the web
        return std::nullopt;

    BitReader reader { data, 2, 0, false };
    std::optional<std::vector<std::uint8_t>> out = inflate_from(reader, max_output);
    if (!out)
        return std::nullopt;
    reader.align();
    if (reader.byte + 4 > data.size())
        return std::nullopt;
    std::uint32_t const stated = (static_cast<std::uint32_t>(data[reader.byte]) << 24)
        | (static_cast<std::uint32_t>(data[reader.byte + 1]) << 16)
        | (static_cast<std::uint32_t>(data[reader.byte + 2]) << 8)
        | static_cast<std::uint32_t>(data[reader.byte + 3]);
    if (adler32(*out) != stated)
        return std::nullopt;
    return out;
}

std::vector<std::uint8_t> zlib_decompress_lenient(std::vector<std::uint8_t> const& data, std::size_t max_output)
{
    // A zlib header when there is one (many writers leave it off), then
    // every byte the stream yields before it ends or breaks.
    std::size_t start = 0;
    if (data.size() >= 2 && (data[0] & 0x0F) == 8 && (static_cast<unsigned>(data[0]) * 256 + data[1]) % 31 == 0)
        start = (data[1] & 0x20) ? 6 : 2;
    BitReader reader { data, start, 0, false };
    std::vector<std::uint8_t> out;
    inflate_into(reader, max_output, out);
    return out;
}

std::optional<std::vector<std::uint8_t>> gzip_decompress(std::vector<std::uint8_t> const& data,
    std::size_t max_output)
{
    if (data.size() < 18)
        return std::nullopt;
    if (data[0] != 0x1F || data[1] != 0x8B || data[2] != 8) // magic + deflate
        return std::nullopt;
    std::uint8_t const flags = data[3];
    if (flags & 0xE0) // reserved bits must be zero
        return std::nullopt;
    std::size_t at = 10;
    if (flags & 0x04) { // FEXTRA
        if (at + 2 > data.size())
            return std::nullopt;
        std::size_t const extra
            = data[at] | (static_cast<std::size_t>(data[at + 1]) << 8);
        at += 2 + extra;
    }
    for (int field = 0; field < 2; ++field) { // FNAME then FCOMMENT
        if (!(flags & (field == 0 ? 0x08 : 0x10)))
            continue;
        while (at < data.size() && data[at] != 0)
            ++at;
        if (at >= data.size())
            return std::nullopt;
        ++at; // the NUL
    }
    if (flags & 0x02) // FHCRC
        at += 2;
    if (at >= data.size())
        return std::nullopt;

    BitReader reader { data, at, 0, false };
    std::optional<std::vector<std::uint8_t>> out = inflate_from(reader, max_output);
    if (!out)
        return std::nullopt;
    reader.align();
    if (reader.byte + 8 > data.size())
        return std::nullopt;
    auto const le32 = [&](std::size_t i) {
        return static_cast<std::uint32_t>(data[i]) | (static_cast<std::uint32_t>(data[i + 1]) << 8)
            | (static_cast<std::uint32_t>(data[i + 2]) << 16)
            | (static_cast<std::uint32_t>(data[i + 3]) << 24);
    };
    if (crc32_of(*out) != le32(reader.byte))
        return std::nullopt;
    if (le32(reader.byte + 4) != static_cast<std::uint32_t>(out->size() & 0xFFFFFFFFu))
        return std::nullopt;
    return out;
}

std::optional<std::vector<std::uint8_t>> gzip_decompress_prefix(std::vector<std::uint8_t> const& data,
    std::size_t max_output)
{
    // The header as far as it has come: too little of it is nothing yet.
    if (data.size() >= 3 && (data[0] != 0x1F || data[1] != 0x8B || data[2] != 8))
        return std::nullopt;
    if (data.size() < 10)
        return std::vector<std::uint8_t> {};
    std::uint8_t const flags = data[3];
    if (flags & 0xE0)
        return std::nullopt;
    std::size_t at = 10;
    if (flags & 0x04) {
        if (at + 2 > data.size())
            return std::vector<std::uint8_t> {};
        at += 2 + (data[at] | (static_cast<std::size_t>(data[at + 1]) << 8));
    }
    for (int field = 0; field < 2; ++field) {
        if (!(flags & (field == 0 ? 0x08 : 0x10)))
            continue;
        while (at < data.size() && data[at] != 0)
            ++at;
        ++at;
    }
    if (flags & 0x02)
        at += 2;
    if (at >= data.size())
        return std::vector<std::uint8_t> {};
    BitReader reader { data, at, 0, false };
    std::vector<std::uint8_t> out;
    if (!inflate_into(reader, max_output, out) && !reader.overrun)
        return std::nullopt;
    return out;
}


bool InflateStream::read_header()
{
    if (m_format == Format::Raw) {
        m_started = true;
        return true;
    }
    if (m_format == Format::Zlib) {
        if (m_data.size() < 2)
            return true;
        unsigned const word = static_cast<unsigned>(m_data[0]) << 8 | m_data[1];
        if ((m_data[0] & 0x0F) != 8 || (m_data[0] >> 4) > 7 || word % 31 != 0 || (m_data[1] & 0x20) != 0)
            return false;
        m_byte = 2;
        m_started = true;
        return true;
    }
    static constexpr std::uint8_t magic[3] = { 0x1F, 0x8B, 8 };
    for (std::size_t i = 0; i < std::min<std::size_t>(3, m_data.size()); ++i) {
        if (m_data[i] != magic[i])
            return false;
    }
    if (m_data.size() < 10)
        return true;
    std::uint8_t const flags = m_data[3];
    if (flags & 0xE0)
        return false;
    std::size_t at = 10;
    if (flags & 0x04) {
        if (at + 2 > m_data.size())
            return true;
        at += 2 + (m_data[at] | (static_cast<std::size_t>(m_data[at + 1]) << 8));
    }
    for (int field = 0; field < 2; ++field) {
        if (!(flags & (field == 0 ? 0x08 : 0x10)))
            continue;
        while (at < m_data.size() && m_data[at] != 0)
            ++at;
        if (at >= m_data.size())
            return true;
        ++at;
    }
    if (flags & 0x02)
        at += 2;
    if (at > m_data.size())
        return true;
    m_byte = at;
    m_started = true;
    return true;
}

bool InflateStream::feed(std::span<std::uint8_t const> bytes, std::vector<std::uint8_t>& out)
{
    if (m_failed || (m_finished && !bytes.empty()))
        return false;
    m_data.insert(m_data.end(), bytes.begin(), bytes.end());
    auto const fail = [&] {
        m_failed = true;
        return false;
    };
    if (!m_started && !read_header())
        return fail();
    if (!m_started || m_finished)
        return true;
    if (!m_body_done) {
        // From the last block begun, which is decoded again whole: what was
        // given of it before is not given twice.
        m_window.resize(m_block_out);
        BitReader reader { m_data, m_byte, m_bit, false };
        BlockMark mark;
        bool const done = inflate_into(reader, static_cast<std::size_t>(-1) / 2, m_window, &mark);
        if (!done && !reader.overrun)
            return fail();
        if (m_window.size() > m_given) {
            std::span<std::uint8_t const> const fresh = std::span(m_window).subspan(m_given);
            out.insert(out.end(), fresh.begin(), fresh.end());
            for (std::uint8_t const byte : fresh) {
                m_crc = crc_table()[(m_crc ^ byte) & 0xFF] ^ (m_crc >> 8);
                m_adler_a = (m_adler_a + byte) % 65521;
                m_adler_b = (m_adler_b + m_adler_a) % 65521;
            }
            m_total += static_cast<std::uint32_t>(fresh.size());
            m_given = m_window.size();
        }
        if (done) {
            reader.align();
            m_byte = reader.byte;
            m_bit = 0;
            m_body_done = true;
            m_window.clear();
        } else {
            m_byte = mark.byte;
            m_bit = mark.bit;
            m_block_out = mark.out;
            // No distance reaches past 32 KB behind the block.
            if (m_block_out > 4 * 32768) {
                std::size_t const past = m_block_out - 32768;
                m_window.erase(m_window.begin(), m_window.begin() + static_cast<std::ptrdiff_t>(past));
                m_block_out -= past;
                m_given -= past;
            }
            if (m_byte > 65536) {
                m_data.erase(m_data.begin(), m_data.begin() + static_cast<std::ptrdiff_t>(m_byte));
                m_byte = 0;
            }
            return true;
        }
    }
    // The checks at the end, and nothing after them.
    std::size_t const trailer = m_format == Format::Raw ? 0 : m_format == Format::Zlib ? 4 : 8;
    std::size_t const left = m_data.size() - m_byte;
    if (left < trailer)
        return true;
    auto const at = [&](std::size_t i) { return static_cast<std::uint32_t>(m_data[m_byte + i]); };
    if (m_format == Format::Zlib && (at(0) << 24 | at(1) << 16 | at(2) << 8 | at(3)) != (m_adler_b << 16 | m_adler_a))
        return fail();
    if (m_format == Format::Gzip
        && ((at(0) | at(1) << 8 | at(2) << 16 | at(3) << 24) != ~m_crc || (at(4) | at(5) << 8 | at(6) << 16 | at(7) << 24) != m_total))
        return fail();
    if (left > trailer)
        return fail();
    m_finished = true;
    m_data.clear();
    m_byte = 0;
    return true;
}

}
