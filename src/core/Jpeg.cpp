#include "core/Jpeg.h"

#include "core/Exif.h"

#include <algorithm>
#include <array>
#include <cstdlib>

namespace sashfold {

namespace {

// Zigzag position k -> natural (row-major) index.
constexpr std::array<std::uint8_t, 64> zigzag_to_natural { 0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };

struct HuffmanTable {
    bool present = false;
    std::array<int, 17> min_code {};
    std::array<int, 18> max_code {}; // -1 where no code has that length
    std::array<int, 17> value_index {};
    std::vector<std::uint8_t> values;

    // Annex C: canonical codes from the counts per length.
    bool build(std::array<std::uint8_t, 17> const& counts, std::vector<std::uint8_t> symbols)
    {
        values = std::move(symbols);
        int code = 0;
        int index = 0;
        for (int length = 1; length <= 16; ++length) {
            value_index[static_cast<std::size_t>(length)] = index;
            min_code[static_cast<std::size_t>(length)] = code;
            int const count = counts[static_cast<std::size_t>(length)];
            code += count;
            index += count;
            max_code[static_cast<std::size_t>(length)] = count ? code - 1 : -1;
            if (code > (1 << length))
                return false; // more codes than the length can hold
            code <<= 1;
        }
        present = index == static_cast<int>(values.size());
        return present;
    }
};

struct Component {
    int id = 0;
    int h = 1; // sampling factors
    int v = 1;
    int quant_table = 0;
    int dc_table = 0;
    int ac_table = 0;
    int dc_prediction = 0;
    // The sample plane, padded to whole MCUs.
    int plane_width = 0;
    int plane_height = 0;
    std::vector<std::uint8_t> plane;
    // Progressive files gather coefficients across scans, block by block
    // in natural order, and transform them once at the end.
    int blocks_wide = 0;
    int blocks_high = 0;
    std::vector<std::int16_t> coefficients;

    std::int16_t* block(int bx, int by)
    {
        return coefficients.data()
            + (static_cast<std::size_t>(by) * static_cast<std::size_t>(blocks_wide) + static_cast<std::size_t>(bx)) * 64;
    }
};

// The entropy-coded segment: bits most significant first, 0xFF00 unstuffed
// to 0xFF, and a marker stops the flow — the reader then feeds zeros, so a
// truncated scan decodes to gray rather than reading past the end.
class BitReader {
public:
    BitReader(std::vector<std::uint8_t> const& bytes, std::size_t at)
        : m_bytes(bytes)
        , m_pos(at)
    {
    }

    std::size_t position() const { return m_pos; }
    bool at_marker() const { return m_at_marker; }
    // True once the data ran out — at a marker or the end of the file — and
    // the reader had to feed zeros: what decoded so far is all there is.
    bool starved() const { return m_at_marker || m_padded; }

    int bit() { return bits(1); }

    int bits(int count)
    {
        while (m_count < count)
            fill();
        int const value = static_cast<int>(m_buffer >> (32 - count));
        m_buffer <<= count;
        m_count -= count;
        return value;
    }

    // Drops buffered bits and stands at the next byte: what a restart wants.
    void restart()
    {
        m_buffer = 0;
        m_count = 0;
        m_at_marker = false;
        m_padded = false;
    }

    // Consumes an RSTn marker at the current byte position; false when it is not there.
    bool take_restart_marker()
    {
        if (m_pos + 1 < m_bytes.size() && m_bytes[m_pos] == 0xFF && m_bytes[m_pos + 1] >= 0xD0
            && m_bytes[m_pos + 1] <= 0xD7) {
            m_pos += 2;
            return true;
        }
        return false;
    }

private:
    void fill()
    {
        std::uint32_t byte = 0;
        if (!m_at_marker && m_pos < m_bytes.size()) {
            byte = m_bytes[m_pos];
            if (byte == 0xFF) {
                std::uint8_t const next = m_pos + 1 < m_bytes.size() ? m_bytes[m_pos + 1] : 0xD9;
                if (next == 0x00) {
                    m_pos += 2; // a stuffed 0xFF data byte
                } else {
                    m_at_marker = true; // a marker: the segment ends here
                    byte = 0;
                }
            } else {
                ++m_pos;
            }
        } else if (!m_at_marker) {
            m_padded = true; // past the end of the file
        }
        m_buffer |= byte << (24 - m_count);
        m_count += 8;
    }

    std::vector<std::uint8_t> const& m_bytes;
    std::size_t m_pos;
    std::uint32_t m_buffer = 0;
    int m_count = 0;
    bool m_at_marker = false;
    bool m_padded = false;
};

// Decodes one Huffman symbol, reading a bit at a time down the lengths (F.2.2.3).
std::optional<int> decode_symbol(BitReader& reader, HuffmanTable const& table)
{
    int code = 0;
    for (int length = 1; length <= 16; ++length) {
        code = (code << 1) | reader.bit();
        auto const l = static_cast<std::size_t>(length);
        if (table.max_code[l] >= 0 && code <= table.max_code[l] && code >= table.min_code[l])
            return table.values[static_cast<std::size_t>(table.value_index[l] + code - table.min_code[l])];
    }
    return std::nullopt;
}

// A magnitude category and its bits to a signed value (F.2.2.1 EXTEND).
int extend(int value, int size)
{
    if (size == 0)
        return 0;
    return value < (1 << (size - 1)) ? value - (1 << size) + 1 : value;
}

// The inverse DCT in 12-bit fixed point: the AAN-derived even/odd
// decomposition every decoder uses, one pass down the columns and one
// across the rows, rounded and level-shifted at the end. Integer only,
// and sixty-four bits wide: a hostile stream's dequantized coefficients
// reach the edge of thirty-two, and the products here are fourteen bits
// wider than their inputs. A well-formed picture never nears either
// limit and comes out the same to the byte.
using Wide = std::int64_t;

constexpr Wide f2f(double value) { return static_cast<Wide>(value * 4096 + (value >= 0 ? 0.5 : -0.5)); }

void idct_1d(Wide s0, Wide s1, Wide s2, Wide s3, Wide s4, Wide s5, Wide s6, Wide s7, Wide& x0, Wide& x1,
    Wide& x2, Wide& x3, Wide& t0, Wide& t1, Wide& t2, Wide& t3)
{
    Wide p2 = s2;
    Wide p3 = s6;
    Wide p1 = (p2 + p3) * f2f(0.5411961);
    t2 = p1 + p3 * f2f(-1.847759065);
    t3 = p1 + p2 * f2f(0.765366865);
    p2 = s0;
    p3 = s4;
    t0 = (p2 + p3) * 4096;
    t1 = (p2 - p3) * 4096;
    x0 = t0 + t3;
    x3 = t0 - t3;
    x1 = t1 + t2;
    x2 = t1 - t2;
    t0 = s7;
    t1 = s5;
    t2 = s3;
    t3 = s1;
    p3 = t0 + t2;
    Wide p4 = t1 + t3;
    p1 = t0 + t3;
    p2 = t1 + t2;
    Wide const p5 = (p3 + p4) * f2f(1.175875602);
    t0 = t0 * f2f(0.298631336);
    t1 = t1 * f2f(2.053119869);
    t2 = t2 * f2f(3.072711026);
    t3 = t3 * f2f(1.501321110);
    p1 = p5 + p1 * f2f(-0.899976223);
    p2 = p5 + p2 * f2f(-2.562915447);
    p3 = p3 * f2f(-1.961570560);
    p4 = p4 * f2f(-0.390180644);
    t3 += p1 + p4;
    t2 += p2 + p3;
    t1 += p2 + p4;
    t0 += p1 + p3;
}

std::uint8_t clamp_sample(Wide value)
{
    return static_cast<std::uint8_t>(std::clamp<Wide>(value, 0, 255));
}

// Dequantized coefficients in natural order -> 8x8 samples at `out` with the given stride.
void idct_block(std::array<int, 64> const& in, std::uint8_t* out, int stride)
{
    std::array<Wide, 64> v {};
    for (int i = 0; i < 8; ++i) {
        if (in[8 + i] == 0 && in[16 + i] == 0 && in[24 + i] == 0 && in[32 + i] == 0 && in[40 + i] == 0
            && in[48 + i] == 0 && in[56 + i] == 0) {
            Wide const dc = Wide(in[i]) * 4;
            for (int row = 0; row < 8; ++row)
                v[static_cast<std::size_t>(row * 8 + i)] = dc;
            continue;
        }
        Wide x0, x1, x2, x3, t0, t1, t2, t3;
        idct_1d(in[i], in[8 + i], in[16 + i], in[24 + i], in[32 + i], in[40 + i], in[48 + i], in[56 + i], x0, x1, x2,
            x3, t0, t1, t2, t3);
        x0 += 512;
        x1 += 512;
        x2 += 512;
        x3 += 512;
        v[static_cast<std::size_t>(0 * 8 + i)] = (x0 + t3) >> 10;
        v[static_cast<std::size_t>(7 * 8 + i)] = (x0 - t3) >> 10;
        v[static_cast<std::size_t>(1 * 8 + i)] = (x1 + t2) >> 10;
        v[static_cast<std::size_t>(6 * 8 + i)] = (x1 - t2) >> 10;
        v[static_cast<std::size_t>(2 * 8 + i)] = (x2 + t1) >> 10;
        v[static_cast<std::size_t>(5 * 8 + i)] = (x2 - t1) >> 10;
        v[static_cast<std::size_t>(3 * 8 + i)] = (x3 + t0) >> 10;
        v[static_cast<std::size_t>(4 * 8 + i)] = (x3 - t0) >> 10;
    }
    for (int row = 0; row < 8; ++row) {
        Wide const* r = &v[static_cast<std::size_t>(row * 8)];
        Wide x0, x1, x2, x3, t0, t1, t2, t3;
        idct_1d(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], x0, x1, x2, x3, t0, t1, t2, t3);
        // Round at 17 fractional bits and add the 128 level shift.
        Wide const bias = 65536 + (128 << 17);
        x0 += bias;
        x1 += bias;
        x2 += bias;
        x3 += bias;
        std::uint8_t* o = out + row * stride;
        o[0] = clamp_sample((x0 + t3) >> 17);
        o[7] = clamp_sample((x0 - t3) >> 17);
        o[1] = clamp_sample((x1 + t2) >> 17);
        o[6] = clamp_sample((x1 - t2) >> 17);
        o[2] = clamp_sample((x2 + t1) >> 17);
        o[5] = clamp_sample((x2 - t1) >> 17);
        o[3] = clamp_sample((x3 + t0) >> 17);
        o[4] = clamp_sample((x3 - t0) >> 17);
    }
}

std::uint16_t read_u16(std::vector<std::uint8_t> const& bytes, std::size_t at)
{
    return static_cast<std::uint16_t>(bytes[at] << 8 | bytes[at + 1]);
}

} // namespace

bool looks_like_jpeg(std::vector<std::uint8_t> const& bytes)
{
    return bytes.size() >= 3 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF;
}

namespace {

// The Huffman tables of the specification's Annex K: what an encoder here
// writes, and what a file without any means (the frames of a camera's
// motion JPEG, which leave them out).
struct CodeTable {
    std::array<std::uint8_t, 16> counts;
    std::vector<std::uint8_t> symbols;
};
CodeTable const code_tables[4] = {
    { { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 }, { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 } },
    { { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D },
        { 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
            0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0,
            0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25, 0x26, 0x27, 0x28,
            0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
            0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
            0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
            0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
            0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5,
            0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2,
            0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8,
            0xF9, 0xFA } },
    { { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 }, { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 } },
    { { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 },
        { 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
            0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0,
            0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19, 0x1A, 0x26,
            0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
            0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
            0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
            0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5,
            0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3,
            0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA,
            0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8,
            0xF9, 0xFA } },
};

// The first two tables of a class, by the names every such file uses.
bool build_standard_table(HuffmanTable& table, bool ac, int id)
{
    if (id > 1)
        return false;
    CodeTable const& standard = code_tables[id * 2 + (ac ? 1 : 0)];
    std::array<std::uint8_t, 17> counts {};
    std::copy(standard.counts.begin(), standard.counts.end(), counts.begin() + 1);
    return table.build(counts, standard.symbols);
}

}

std::optional<JpegSamples> decode_jpeg_samples(std::vector<std::uint8_t> const& bytes, std::size_t max_pixels)
{
    if (!looks_like_jpeg(bytes))
        return std::nullopt;

    std::array<std::array<std::uint16_t, 64>, 4> quant {}; // in zigzag order
    std::array<bool, 4> quant_present {};
    std::array<HuffmanTable, 4> dc_tables;
    std::array<HuffmanTable, 4> ac_tables;
    std::vector<Component> components;
    int width = 0;
    int height = 0;
    int h_max = 1;
    int v_max = 1;
    int mcus_x = 0;
    int mcus_y = 0;
    int restart_interval = 0;
    bool frame_seen = false;
    bool progressive = false;
    bool adobe = false; // an Adobe APP14 segment was seen
    int adobe_transform = -1; // its color transform: 0 none, 1 YCbCr, 2 YCCK
    bool any_scan = false;
    std::array<std::uint8_t, 64> natural_to_zigzag {};
    for (std::size_t k = 0; k < 64; ++k)
        natural_to_zigzag[zigzag_to_natural[k]] = static_cast<std::uint8_t>(k);

    std::size_t at = 2;
    while (at + 4 <= bytes.size()) {
        if (bytes[at] != 0xFF) {
            ++at; // stray bytes between segments
            continue;
        }
        std::uint8_t const marker = bytes[at + 1];
        if (marker == 0xFF) {
            ++at; // fill bytes
            continue;
        }
        at += 2;
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7))
            continue; // SOI again, or a stray restart: no payload
        if (marker == 0xD9)
            break; // EOI
        if (at + 2 > bytes.size())
            return std::nullopt;
        std::size_t const length = read_u16(bytes, at);
        if (length < 2 || at + length > bytes.size())
            return std::nullopt;
        std::size_t const segment = at + 2;
        std::size_t const segment_end = at + length;
        at = segment_end;

        switch (marker) {
        case 0xDB: { // DQT
            std::size_t p = segment;
            while (p < segment_end) {
                int const precision = bytes[p] >> 4;
                int const id = bytes[p] & 0x0F;
                if (id > 3 || precision > 1)
                    return std::nullopt;
                std::size_t const entry = precision ? 2 : 1;
                if (p + 1 + 64 * entry > segment_end)
                    return std::nullopt;
                for (int k = 0; k < 64; ++k) {
                    std::size_t const q = p + 1 + static_cast<std::size_t>(k) * entry;
                    quant[static_cast<std::size_t>(id)][static_cast<std::size_t>(k)]
                        = precision ? read_u16(bytes, q) : bytes[q];
                }
                quant_present[static_cast<std::size_t>(id)] = true;
                p += 1 + 64 * entry;
            }
            break;
        }
        case 0xC4: { // DHT
            std::size_t p = segment;
            while (p + 17 <= segment_end) {
                int const table_class = bytes[p] >> 4;
                int const id = bytes[p] & 0x0F;
                if (table_class > 1 || id > 3)
                    return std::nullopt;
                std::array<std::uint8_t, 17> counts {};
                std::size_t total = 0;
                for (int code_length = 1; code_length <= 16; ++code_length) {
                    counts[static_cast<std::size_t>(code_length)] = bytes[p + static_cast<std::size_t>(code_length)];
                    total += counts[static_cast<std::size_t>(code_length)];
                }
                if (total > 256 || p + 17 + total > segment_end)
                    return std::nullopt;
                std::vector<std::uint8_t> symbols(bytes.begin() + static_cast<std::ptrdiff_t>(p + 17),
                    bytes.begin() + static_cast<std::ptrdiff_t>(p + 17 + total));
                HuffmanTable& table = table_class == 0 ? dc_tables[static_cast<std::size_t>(id)]
                                                       : ac_tables[static_cast<std::size_t>(id)];
                if (!table.build(counts, std::move(symbols)))
                    return std::nullopt;
                p += 17 + total;
            }
            break;
        }
        case 0xDD: // DRI
            if (length < 4)
                return std::nullopt;
            restart_interval = read_u16(bytes, segment);
            break;
        case 0xEE: // APP14: Adobe's color transform flag
            if (length >= 14 && bytes[segment] == 'A' && bytes[segment + 1] == 'd' && bytes[segment + 2] == 'o'
                && bytes[segment + 3] == 'b' && bytes[segment + 4] == 'e')
            {
                adobe = true;
                adobe_transform = bytes[segment + 11];
            }
            break;
        case 0xC0:
        case 0xC1:
        case 0xC2: { // SOF0 baseline, SOF1 extended sequential, SOF2 progressive; all Huffman, 8 bits
            if (frame_seen || length < 8)
                return std::nullopt;
            progressive = marker == 0xC2;
            int const precision = bytes[segment];
            height = read_u16(bytes, segment + 1);
            width = read_u16(bytes, segment + 3);
            int const count = bytes[segment + 5];
            if (precision != 8 || width == 0 || height == 0 || (count != 1 && count != 3 && count != 4)
                || static_cast<std::size_t>(width) * static_cast<std::size_t>(height) > max_pixels
                || length < 8 + static_cast<std::size_t>(count) * 3)
                return std::nullopt;
            for (int i = 0; i < count; ++i) {
                std::size_t const c = segment + 6 + static_cast<std::size_t>(i) * 3;
                Component component;
                component.id = bytes[c];
                component.h = bytes[c + 1] >> 4;
                component.v = bytes[c + 1] & 0x0F;
                component.quant_table = bytes[c + 2];
                if (component.h < 1 || component.h > 4 || component.v < 1 || component.v > 4
                    || component.quant_table > 3)
                    return std::nullopt;
                h_max = std::max(h_max, component.h);
                v_max = std::max(v_max, component.v);
                components.push_back(component);
            }
            mcus_x = (width + 8 * h_max - 1) / (8 * h_max);
            mcus_y = (height + 8 * v_max - 1) / (8 * v_max);
            for (Component& component : components) {
                component.plane_width = mcus_x * component.h * 8;
                component.plane_height = mcus_y * component.v * 8;
                component.plane.assign(static_cast<std::size_t>(component.plane_width)
                        * static_cast<std::size_t>(component.plane_height),
                    128);
                if (progressive) {
                    component.blocks_wide = mcus_x * component.h;
                    component.blocks_high = mcus_y * component.v;
                    component.coefficients.assign(static_cast<std::size_t>(component.blocks_wide)
                            * static_cast<std::size_t>(component.blocks_high) * 64,
                        0);
                }
            }
            frame_seen = true;
            break;
        }
        case 0xC3:
        case 0xC5:
        case 0xC6:
        case 0xC7:
        case 0xC9:
        case 0xCA:
        case 0xCB:
        case 0xCD:
        case 0xCE:
        case 0xCF:
            return std::nullopt; // progressive, lossless, hierarchical, arithmetic: declined
        case 0xDA: { // SOS: the scan header, then the entropy-coded data
            if (!frame_seen || length < 6)
                return std::nullopt;
            int const scan_count = bytes[segment];
            if (scan_count < 1 || scan_count > static_cast<int>(components.size())
                || length < 6 + static_cast<std::size_t>(scan_count) * 2)
                return std::nullopt;
            // Ss, Se, Ah/Al: the spectral band and the successive-approximation
            // bit position. Sequential scans cover the whole block at once.
            std::size_t const s = segment + 1 + static_cast<std::size_t>(scan_count) * 2;
            int const spectral_start = bytes[s];
            int const spectral_end = bytes[s + 1];
            int const ah = bytes[s + 2] >> 4;
            int const al = bytes[s + 2] & 0x0F;
            if (!progressive) {
                if (spectral_start != 0 || spectral_end != 63 || ah != 0 || al != 0)
                    return std::nullopt;
            } else {
                bool const dc_scan = spectral_start == 0;
                if ((dc_scan && spectral_end != 0) || (!dc_scan && (spectral_end < spectral_start || spectral_end > 63))
                    || (!dc_scan && scan_count != 1) || ah > 13 || al > 13)
                    return std::nullopt;
            }
            // A scan needs only the tables it reads: progressive encoders
            // define the AC tables just before the first AC scan, and a DC
            // refinement scan reads raw bits with no table at all.
            bool const needs_dc = !progressive || (spectral_start == 0 && ah == 0);
            bool const needs_ac = !progressive || spectral_start > 0;
            std::vector<Component*> scan;
            for (int i = 0; i < scan_count; ++i) {
                std::size_t const c = segment + 1 + static_cast<std::size_t>(i) * 2;
                int const id = bytes[c];
                Component* found = nullptr;
                for (Component& component : components) {
                    if (component.id == id)
                        found = &component;
                }
                if (!found)
                    return std::nullopt;
                found->dc_table = bytes[c + 1] >> 4;
                found->ac_table = bytes[c + 1] & 0x0F;
                if (found->dc_table > 3 || found->ac_table > 3)
                    return std::nullopt;
                HuffmanTable& dc = dc_tables[static_cast<std::size_t>(found->dc_table)];
                HuffmanTable& ac = ac_tables[static_cast<std::size_t>(found->ac_table)];
                if ((needs_dc && !dc.present && !build_standard_table(dc, false, found->dc_table))
                    || (needs_ac && !ac.present && !build_standard_table(ac, true, found->ac_table))
                    || !quant_present[static_cast<std::size_t>(found->quant_table)])
                    return std::nullopt;
                scan.push_back(found);
            }

            for (Component& component : components)
                component.dc_prediction = 0;
            BitReader reader(bytes, segment_end);
            any_scan = true;
            int eob_run = 0; // progressive AC scans: blocks with nothing more in the band

            // Progressive: DC scans deliver or refine the DC bit at `al`; AC
            // scans deliver a band's coefficients, first or refined, with
            // end-of-band runs across blocks.
            auto const decode_progressive_block = [&](Component& component, int block_x, int block_y) {
                if (block_x >= component.blocks_wide || block_y >= component.blocks_high)
                    return true;
                std::int16_t* block = component.block(block_x, block_y);
                if (spectral_start == 0) {
                    if (ah == 0) {
                        std::optional<int> const dc_size
                            = decode_symbol(reader, dc_tables[static_cast<std::size_t>(component.dc_table)]);
                        if (!dc_size || *dc_size > 11)
                            return false;
                        int const diff = extend(*dc_size ? reader.bits(*dc_size) : 0, *dc_size);
                        // A DC value is twelve bits in any well-formed stream; a hostile
                        // one that keeps adding is held at sixteen, where every product
                        // it feeds still fits.
                        component.dc_prediction = std::clamp(component.dc_prediction + diff, -32768, 32767);
                        block[0] = static_cast<std::int16_t>(component.dc_prediction * (1 << al));
                    } else if (reader.bit()) {
                        block[0] = static_cast<std::int16_t>(block[0] | (1 << al));
                    }
                    return true;
                }
                HuffmanTable const& ac = ac_tables[static_cast<std::size_t>(component.ac_table)];
                if (ah == 0) {
                    if (eob_run > 0) {
                        --eob_run;
                        return true;
                    }
                    int k = spectral_start;
                    do {
                        std::optional<int> const symbol = decode_symbol(reader, ac);
                        if (!symbol)
                            return false;
                        int const run = *symbol >> 4;
                        int const size = *symbol & 0x0F;
                        if (size == 0) {
                            if (run < 15) {
                                eob_run = 1 << run;
                                if (run)
                                    eob_run += reader.bits(run);
                                --eob_run;
                                break;
                            }
                            k += 16;
                        } else {
                            k += run;
                            if (k > 63)
                                return false;
                            block[zigzag_to_natural[static_cast<std::size_t>(k++)]]
                                = static_cast<std::int16_t>(extend(reader.bits(size), size) * (1 << al));
                        }
                    } while (k <= spectral_end);
                    return true;
                }
                // Refinement: one more bit for every coefficient the band already
                // has, and new coefficients of magnitude one.
                int const bit = 1 << al;
                auto const refine = [&](std::int16_t& coefficient) {
                    if (reader.bit() && (coefficient & bit) == 0)
                        coefficient = static_cast<std::int16_t>(coefficient + (coefficient > 0 ? bit : -bit));
                };
                if (eob_run > 0) {
                    --eob_run;
                    for (int k = spectral_start; k <= spectral_end; ++k) {
                        std::int16_t& coefficient = block[zigzag_to_natural[static_cast<std::size_t>(k)]];
                        if (coefficient != 0)
                            refine(coefficient);
                    }
                    return true;
                }
                int k = spectral_start;
                do {
                    std::optional<int> const symbol = decode_symbol(reader, ac);
                    if (!symbol)
                        return false;
                    int run = *symbol >> 4;
                    int const size = *symbol & 0x0F;
                    int value = 0;
                    if (size == 0) {
                        if (run < 15) {
                            eob_run = (1 << run) - 1;
                            if (run)
                                eob_run += reader.bits(run);
                            run = 64; // the band's remaining coefficients are only refined
                        }
                    } else {
                        if (size != 1)
                            return false;
                        value = reader.bit() ? bit : -bit;
                    }
                    while (k <= spectral_end) {
                        std::int16_t& coefficient = block[zigzag_to_natural[static_cast<std::size_t>(k++)]];
                        if (coefficient != 0) {
                            refine(coefficient);
                        } else {
                            if (run == 0) {
                                coefficient = static_cast<std::int16_t>(value);
                                break;
                            }
                            --run;
                        }
                    }
                } while (k <= spectral_end);
                return true;
            };
            auto const decode_block = [&](Component& component, int block_x, int block_y) {
                std::array<int, 64> coefficients {};
                std::array<std::uint16_t, 64> const& q = quant[static_cast<std::size_t>(component.quant_table)];
                std::optional<int> const dc_size
                    = decode_symbol(reader, dc_tables[static_cast<std::size_t>(component.dc_table)]);
                if (!dc_size || *dc_size > 11)
                    return false;
                int const diff = extend(*dc_size ? reader.bits(*dc_size) : 0, *dc_size);
                component.dc_prediction = std::clamp(component.dc_prediction + diff, -32768, 32767); // as above
                coefficients[0] = component.dc_prediction * q[0];
                for (int k = 1; k < 64;) {
                    std::optional<int> const symbol
                        = decode_symbol(reader, ac_tables[static_cast<std::size_t>(component.ac_table)]);
                    if (!symbol)
                        return false;
                    int const run = *symbol >> 4;
                    int const size = *symbol & 0x0F;
                    if (size == 0) {
                        if (run != 15)
                            break; // end of block
                        k += 16;
                        continue;
                    }
                    k += run;
                    if (k > 63)
                        return false;
                    coefficients[zigzag_to_natural[static_cast<std::size_t>(k)]]
                        = extend(reader.bits(size), size) * q[static_cast<std::size_t>(k)];
                    ++k;
                }
                if (block_x * 8 + 8 > component.plane_width || block_y * 8 + 8 > component.plane_height)
                    return true; // a block past the plane: nothing to place
                idct_block(coefficients,
                    component.plane.data() + static_cast<std::size_t>(block_y) * 8 * static_cast<std::size_t>(component.plane_width)
                        + static_cast<std::size_t>(block_x) * 8,
                    component.plane_width);
                return true;
            };

            // Non-interleaved scans walk one component's own block grid;
            // interleaved scans walk MCUs.
            int units_x;
            int units_y;
            if (scan.size() == 1) {
                Component const& only = *scan[0];
                units_x = (width * only.h / h_max + 7) / 8;
                units_y = (height * only.v / v_max + 7) / 8;
                units_x = std::max(units_x, ((width * only.h + h_max - 1) / h_max + 7) / 8);
                units_y = std::max(units_y, ((height * only.v + v_max - 1) / v_max + 7) / 8);
            } else {
                units_x = mcus_x;
                units_y = mcus_y;
            }
            bool stopped = false;
            int until_restart = restart_interval;
            for (int uy = 0; uy < units_y && !stopped; ++uy) {
                for (int ux = 0; ux < units_x && !stopped; ++ux) {
                    if (restart_interval && until_restart == 0) {
                        reader.restart();
                        if (!reader.take_restart_marker()) {
                            stopped = true; // out of step: keep what decoded
                            break;
                        }
                        for (Component* component : scan)
                            component->dc_prediction = 0;
                        eob_run = 0;
                        until_restart = restart_interval;
                    }
                    auto const one_block = [&](Component& component, int block_x, int block_y) {
                        return progressive ? decode_progressive_block(component, block_x, block_y)
                                           : decode_block(component, block_x, block_y);
                    };
                    if (scan.size() == 1) {
                        if (!one_block(*scan[0], ux, uy))
                            stopped = true;
                    } else {
                        for (Component* component : scan) {
                            for (int v = 0; v < component->v && !stopped; ++v) {
                                for (int h = 0; h < component->h && !stopped; ++h) {
                                    if (!one_block(*component, ux * component->h + h, uy * component->v + v))
                                        stopped = true;
                                }
                            }
                        }
                    }
                    // Data that ran out mid-scan: the rest of the picture stays gray.
                    if (reader.starved())
                        stopped = true;
                    if (restart_interval)
                        --until_restart;
                }
            }
            // Resume at the byte after the scan's data: from the reader's
            // position, skip to the next marker.
            at = reader.position();
            while (at + 1 < bytes.size() && !(bytes[at] == 0xFF && bytes[at + 1] != 0 && !(bytes[at + 1] >= 0xD0 && bytes[at + 1] <= 0xD7)))
                ++at;
            break;
        }
        default:
            break; // APPn, COM, DNL and the rest: skipped
        }
    }
    if (!frame_seen || !any_scan)
        return std::nullopt;

    // Progressive: every block's coefficients are in; dequantize and transform.
    if (progressive) {
        for (Component& component : components) {
            std::array<std::uint16_t, 64> const& q = quant[static_cast<std::size_t>(component.quant_table)];
            for (int by = 0; by < component.blocks_high; ++by) {
                for (int bx = 0; bx < component.blocks_wide; ++bx) {
                    std::int16_t const* block = component.block(bx, by);
                    std::array<int, 64> dequantized {};
                    for (std::size_t i = 0; i < 64; ++i)
                        dequantized[i] = block[i] * q[natural_to_zigzag[i]];
                    idct_block(dequantized,
                        component.plane.data()
                            + static_cast<std::size_t>(by) * 8 * static_cast<std::size_t>(component.plane_width)
                            + static_cast<std::size_t>(bx) * 8,
                        component.plane_width);
                }
            }
        }
    }

    // Samples to pixels. A subsampled plane is read bilinearly between the
    // samples whose centers straddle the pixel (the 3/4-1/4 weights of the
    // usual "fancy" upsampling at factor two), edges replicated, integer
    // arithmetic; a full-resolution plane is read straight.
    JpegSamples out;
    out.width = width;
    out.height = height;
    out.components = static_cast<int>(components.size());
    out.adobe = adobe;
    out.samples.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * components.size());
    bool const color = components.size() == 3;
    // Three components are YCbCr unless Adobe says transform 0 or the ids
    // spell RGB; four are YCCK only when Adobe says transform 2.
    bool const ycbcr = color && adobe_transform != 0
        && !(components[0].id == 'R' && components[1].id == 'G' && components[2].id == 'B');
    bool const ycck = components.size() == 4 && adobe_transform == 2;
    auto const axis = [](int pixel, int factor, int factor_max, int valid, int& i0, int& i1, int& remainder,
                          int& denominator) {
        denominator = 2 * factor_max;
        int const numerator = (2 * pixel + 1) * factor - factor_max; // the sample coordinate, times denominator
        if (numerator <= 0) {
            i0 = i1 = 0;
            remainder = 0;
            return;
        }
        i0 = std::min(numerator / denominator, valid - 1);
        remainder = i0 == valid - 1 ? 0 : numerator % denominator;
        i1 = std::min(i0 + 1, valid - 1);
    };
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            auto const sample = [&](Component const& component) {
                auto const plane_at = [&](int sx, int sy) {
                    return static_cast<int>(component.plane[static_cast<std::size_t>(sy)
                            * static_cast<std::size_t>(component.plane_width)
                        + static_cast<std::size_t>(sx)]);
                };
                if (component.h == h_max && component.v == v_max)
                    return plane_at(x, y);
                int const valid_width = (width * component.h + h_max - 1) / h_max;
                int const valid_height = (height * component.v + v_max - 1) / v_max;
                int x0, x1, rx, dx;
                int y0, y1, ry, dy;
                axis(x, component.h, h_max, valid_width, x0, x1, rx, dx);
                axis(y, component.v, v_max, valid_height, y0, y1, ry, dy);
                int const top = plane_at(x0, y0) * (dx - rx) + plane_at(x1, y0) * rx;
                int const bottom = plane_at(x0, y1) * (dx - rx) + plane_at(x1, y1) * rx;
                return (top * (dy - ry) + bottom * ry + dx * dy / 2) / (dx * dy);
            };
            std::uint8_t* const pixel = out.samples.data()
                + (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * components.size();
            if (!color && !ycck) {
                for (std::size_t c = 0; c < components.size(); ++c)
                    pixel[c] = static_cast<std::uint8_t>(sample(components[c]));
                continue;
            }
            int const c0 = sample(components[0]);
            int const c1 = sample(components[1]);
            int const c2 = sample(components[2]);
            if (color && !ycbcr) {
                pixel[0] = static_cast<std::uint8_t>(c0);
                pixel[1] = static_cast<std::uint8_t>(c1);
                pixel[2] = static_cast<std::uint8_t>(c2);
                continue;
            }
            // ITU-R BT.601 in 16.16 fixed point, rounded.
            int const cb = c1 - 128;
            int const cr = c2 - 128;
            int const r = c0 + ((91881 * cr + 32768) >> 16);
            int const g = c0 - ((22554 * cb + 46802 * cr + 32768) >> 16);
            int const b = c0 + ((116130 * cb + 32768) >> 16);
            if (ycck) {
                // YCCK: the YCbCr part decodes to the complement of CMY; K is as stored.
                pixel[0] = static_cast<std::uint8_t>(255 - clamp_sample(r));
                pixel[1] = static_cast<std::uint8_t>(255 - clamp_sample(g));
                pixel[2] = static_cast<std::uint8_t>(255 - clamp_sample(b));
                pixel[3] = static_cast<std::uint8_t>(sample(components[3]));
                continue;
            }
            pixel[0] = clamp_sample(r);
            pixel[1] = clamp_sample(g);
            pixel[2] = clamp_sample(b);
        }
    }
    return out;
}

std::optional<Bitmap> decode_jpeg(std::vector<std::uint8_t> const& bytes, std::size_t max_pixels)
{
    std::optional<JpegSamples> const samples = decode_jpeg_samples(bytes, max_pixels);
    if (!samples || (samples->components != 1 && samples->components != 3 && samples->components != 4))
        return std::nullopt;
    Bitmap out(samples->width, samples->height, Color::rgb(0, 0, 0));
    std::uint8_t const* in = samples->samples.data();
    for (int y = 0; y < samples->height; ++y) {
        for (int x = 0; x < samples->width; ++x) {
            if (samples->components == 1) {
                out.set_pixel(x, y, Color::rgb(in[0], in[0], in[0]));
            } else if (samples->components == 3) {
                out.set_pixel(x, y, Color::rgb(in[0], in[1], in[2]));
            } else {
                // CMYK, as browsers show it: an Adobe file stores the inks
                // inverted (Photoshop's convention); then the plain
                // complement of each ink times the black's.
                int c = in[0];
                int m = in[1];
                int ye = in[2];
                int k = in[3];
                if (samples->adobe) {
                    c = 255 - c;
                    m = 255 - m;
                    ye = 255 - ye;
                    k = 255 - k;
                }
                auto const channel = [k](int ink) { return static_cast<std::uint8_t>(((255 - ink) * (255 - k) + 127) / 255); };
                out.set_pixel(x, y, Color::rgb(channel(c), channel(m), channel(ye)));
            }
            in += samples->components;
        }
    }
    out.natural.resolution = jpeg_resolution(bytes);
    // Shown the way its Exif block says the camera was held.
    return oriented(std::move(out), jpeg_orientation(bytes));
}


// --- Writing ------------------------------------------------------------------------

namespace {

// The quantization tables of the specification's Annex K, for quality 50,
// in natural order; and its Huffman tables, whose codes are in the file.
constexpr std::array<std::uint8_t, 64> luma_steps { 16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77,
    24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99 };
constexpr std::array<std::uint8_t, 64> chroma_steps { 17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99 };

struct Codes {
    std::array<std::uint16_t, 256> code {};
    std::array<std::uint8_t, 256> length {};

    explicit Codes(CodeTable const& table)
    {
        unsigned next = 0;
        std::size_t at = 0;
        for (std::size_t bits = 0; bits < 16; ++bits, next <<= 1) {
            for (int i = 0; i < table.counts[bits]; ++i, ++next, ++at) {
                code[table.symbols[at]] = static_cast<std::uint16_t>(next);
                length[table.symbols[at]] = static_cast<std::uint8_t>(bits + 1);
            }
        }
    }
};

struct BitWriter {
    std::vector<std::uint8_t>& out;
    std::uint32_t held = 0;
    int count = 0;

    void put(std::uint32_t bits, int length)
    {
        held = (held << length) | (bits & ((1u << length) - 1u));
        count += length;
        while (count >= 8) {
            count -= 8;
            std::uint8_t const byte = static_cast<std::uint8_t>(held >> count);
            out.push_back(byte);
            if (byte == 0xFF)
                out.push_back(0); // so that it is no marker
        }
        held &= (1u << count) - 1u;
    }
    void finish()
    {
        if (count > 0)
            put(0x7F, 8 - count);
    }
};

// The cosine transform's factors, times 8192.
constexpr std::array<std::array<int, 8>, 8> wave_factors = [] {
    constexpr int cosines[9] = { 4096, 4017, 3784, 3406, 2896, 2276, 1567, 799, 0 }; // half of cos(n pi / 16)
    std::array<std::array<int, 8>, 8> out {};
    for (int wave = 0; wave < 8; ++wave) {
        for (int x = 0; x < 8; ++x) {
            int turn = (2 * x + 1) * wave % 32;
            if (turn > 16)
                turn = 32 - turn;
            out[static_cast<std::size_t>(wave)][static_cast<std::size_t>(x)] = wave == 0 ? 2896 : turn <= 8 ? cosines[turn] : -cosines[16 - turn];
        }
    }
    return out;
}();

// One block of samples, less 128, as its quantized waves in natural order.
void transform(std::array<int, 64> const& samples, std::array<int, 64> const& steps, std::array<int, 64>& out)
{
    std::array<int, 64> rows;
    for (std::size_t y = 0; y < 8; ++y) {
        for (std::size_t wave = 0; wave < 8; ++wave) {
            int sum = 0;
            for (std::size_t x = 0; x < 8; ++x)
                sum += samples[y * 8 + x] * wave_factors[wave][x];
            rows[y * 8 + wave] = (sum + 512) >> 10;
        }
    }
    for (std::size_t wave = 0; wave < 8; ++wave) {
        for (std::size_t x = 0; x < 8; ++x) {
            int sum = 0;
            for (std::size_t y = 0; y < 8; ++y)
                sum += rows[y * 8 + x] * wave_factors[wave][y];
            int const step = steps[wave * 8 + x] << 16;
            out[wave * 8 + x] = sum >= 0 ? (sum + step / 2) / step : -((step / 2 - sum) / step);
        }
    }
}

int bit_length(int value)
{
    int length = 0;
    for (unsigned rest = static_cast<unsigned>(std::abs(value)); rest != 0; rest >>= 1)
        ++length;
    return length;
}

} // namespace

std::vector<std::uint8_t> encode_jpeg(Bitmap const& bitmap, int quality)
{
    int const width = bitmap.width();
    int const height = bitmap.height();
    if (width <= 0 || height <= 0 || width > 65535 || height > 65535)
        return {};
    quality = std::clamp(quality, 1, 100);
    int const scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    std::array<std::array<int, 64>, 2> steps;
    for (std::size_t i = 0; i < 64; ++i) {
        steps[0][i] = std::clamp((luma_steps[i] * scale + 50) / 100, 1, 255);
        steps[1][i] = std::clamp((chroma_steps[i] * scale + 50) / 100, 1, 255);
    }
    int const spread = quality == 100 ? 1 : 2; // pixels to a sample of color, each way

    std::vector<std::uint8_t> out;
    auto const byte = [&out](int value) { out.push_back(static_cast<std::uint8_t>(value)); };
    auto const word = [&](int value) { byte(value >> 8), byte(value & 0xFF); };
    word(0xFFD8);
    word(0xFFE0);
    word(16);
    for (int const one : { 0x4A, 0x46, 0x49, 0x46, 0, 1, 1, 0, 0, 1, 0, 1, 0, 0 }) // "JFIF", 1.1, square pixels
        byte(one);
    for (int table = 0; table < 2; ++table) {
        word(0xFFDB);
        word(67);
        byte(table);
        for (std::size_t k = 0; k < 64; ++k)
            byte(steps[static_cast<std::size_t>(table)][zigzag_to_natural[k]]);
    }
    word(0xFFC0);
    word(17);
    byte(8);
    word(height);
    word(width);
    byte(3);
    for (int component = 0; component < 3; ++component) {
        byte(component + 1);
        byte(component == 0 ? spread * 0x11 : 0x11);
        byte(component == 0 ? 0 : 1);
    }
    for (int table = 0; table < 4; ++table) {
        CodeTable const& codes = code_tables[table];
        word(0xFFC4);
        word(19 + static_cast<int>(codes.symbols.size()));
        byte((table % 2) * 16 + table / 2);
        out.insert(out.end(), codes.counts.begin(), codes.counts.end());
        out.insert(out.end(), codes.symbols.begin(), codes.symbols.end());
    }
    word(0xFFDA);
    word(12);
    byte(3);
    for (int component = 0; component < 3; ++component) {
        byte(component + 1);
        byte(component == 0 ? 0 : 0x11);
    }
    byte(0);
    byte(63);
    byte(0);

    static Codes const codes[4] = { Codes(code_tables[0]), Codes(code_tables[1]), Codes(code_tables[2]), Codes(code_tables[3]) };
    BitWriter bits { out };
    std::array<int, 3> before { 0, 0, 0 };
    auto const write_block = [&](std::array<int, 64> const& samples, std::size_t component) {
        std::size_t const kind = component == 0 ? 0 : 1;
        Codes const& first = codes[kind * 2];
        Codes const& rest = codes[kind * 2 + 1];
        std::array<int, 64> waves;
        transform(samples, steps[kind], waves);
        auto const put = [&](Codes const& table, int zeros, int value) {
            int const length = bit_length(value);
            std::size_t const symbol = static_cast<std::size_t>(zeros * 16 + length);
            bits.put(table.code[symbol], table.length[symbol]);
            if (length > 0)
                bits.put(static_cast<std::uint32_t>(value > 0 ? value : value + (1 << length) - 1), length);
        };
        put(first, 0, waves[0] - before[component]);
        before[component] = waves[0];
        int zeros = 0;
        for (std::size_t k = 1; k < 64; ++k) {
            int const value = std::clamp(waves[zigzag_to_natural[k]], -1023, 1023);
            if (value == 0) {
                ++zeros;
                continue;
            }
            for (; zeros > 15; zeros -= 16)
                put(rest, 15, 0);
            put(rest, zeros, value);
            zeros = 0;
        }
        if (zeros > 0)
            put(rest, 0, 0);
    };

    // A square of blocks at a time; past the edges the last pixel goes on.
    std::size_t const side = static_cast<std::size_t>(spread) * 8;
    std::array<std::array<int, 256>, 3> square {};
    std::array<int, 64> block;
    for (int top = 0; top < height; top += static_cast<int>(side)) {
        for (int left = 0; left < width; left += static_cast<int>(side)) {
            for (std::size_t y = 0; y < side; ++y) {
                for (std::size_t x = 0; x < side; ++x) {
                    Color const color = bitmap.pixel(std::min(left + static_cast<int>(x), width - 1), std::min(top + static_cast<int>(y), height - 1));
                    int const r = color.a == 255 ? color.r : (color.r * color.a + 127) / 255;
                    int const g = color.a == 255 ? color.g : (color.g * color.a + 127) / 255;
                    int const b = color.a == 255 ? color.b : (color.b * color.a + 127) / 255;
                    std::size_t const at = y * side + x;
                    square[0][at] = ((19595 * r + 38470 * g + 7471 * b + 32768) >> 16) - 128;
                    square[1][at] = (-11059 * r - 21709 * g + 32768 * b + 32767) >> 16;
                    square[2][at] = (32768 * r - 27439 * g - 5329 * b + 32767) >> 16;
                }
            }
            for (std::size_t from_y = 0; from_y < side; from_y += 8) {
                for (std::size_t from_x = 0; from_x < side; from_x += 8) {
                    for (std::size_t i = 0; i < 64; ++i)
                        block[i] = square[0][(from_y + i / 8) * side + from_x + i % 8];
                    write_block(block, 0);
                }
            }
            for (std::size_t component = 1; component < 3; ++component) {
                std::array<int, 256> const& all = square[component];
                for (std::size_t i = 0; i < 64; ++i) {
                    std::size_t const at = i / 8 * static_cast<std::size_t>(spread) * side + i % 8 * static_cast<std::size_t>(spread);
                    block[i] = spread == 1 ? all[at] : (all[at] + all[at + 1] + all[at + side] + all[at + side + 1] + 2) >> 2;
                }
                write_block(block, component);
            }
        }
    }
    bits.finish();
    word(0xFFD9);
    return out;
}
}
