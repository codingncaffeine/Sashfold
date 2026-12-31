#include "media/Flac.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace sashfold::media {

namespace {

// Bits most significant first, through a 64-bit cache; past the end,
// zeros and a flag.
class Bits {
public:
    explicit Bits(std::span<std::uint8_t const> bytes)
        : m_data(bytes.data())
        , m_size(bytes.size())
    {
    }
    std::uint32_t read(int count)
    {
        if (count == 0)
            return 0;
        fill(count);
        std::uint32_t const value = static_cast<std::uint32_t>(m_cache >> (64 - count));
        m_cache <<= count;
        m_cached -= count;
        return value;
    }
    std::int32_t read_signed(int count)
    {
        if (count == 0)
            return 0;
        std::uint32_t const value = read(count);
        std::uint32_t const sign = 1u << (count - 1);
        return static_cast<std::int32_t>((value ^ sign) - sign);
    }
    // Zeros up to the next one, the one taken.
    std::uint32_t unary()
    {
        std::uint32_t zeros = 0;
        for (;;) {
            fill(1);
            if (m_cached == 0 || m_overrun)
                return zeros;
            if (m_cache == 0) {
                zeros += static_cast<std::uint32_t>(m_cached);
                m_cached = 0;
                if (zeros > (1u << 24))
                    return zeros;
                continue;
            }
            int const lead = __builtin_clzll(m_cache);
            if (lead < m_cached) {
                zeros += static_cast<std::uint32_t>(lead);
                m_cache <<= lead + 1;
                m_cached -= lead + 1;
                return zeros;
            }
            zeros += static_cast<std::uint32_t>(m_cached);
            m_cache = 0;
            m_cached = 0;
        }
    }
    void align()
    {
        int const drop = m_cached % 8;
        m_cache <<= drop;
        m_cached -= drop;
    }
    std::size_t byte_position() const { return m_at - static_cast<std::size_t>(m_cached / 8); }
    bool overrun() const { return m_overrun; }

private:
    void fill(int need)
    {
        while (m_cached < need) {
            if (m_cached > 56)
                return;
            std::uint64_t byte = 0;
            if (m_at < m_size)
                byte = m_data[m_at];
            else
                m_overrun = true;
            ++m_at;
            m_cache |= byte << (56 - m_cached);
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

std::uint8_t crc8(std::span<std::uint8_t const> bytes)
{
    std::uint8_t crc = 0;
    for (std::uint8_t b : bytes) {
        crc ^= b;
        for (int i = 0; i < 8; ++i)
            crc = static_cast<std::uint8_t>((crc & 0x80) ? (crc << 1) ^ 0x07 : crc << 1);
    }
    return crc;
}

std::array<std::uint16_t, 256> const& crc16_table()
{
    static std::array<std::uint16_t, 256> const table = [] {
        std::array<std::uint16_t, 256> made {};
        for (unsigned i = 0; i < 256; ++i) {
            std::uint16_t crc = static_cast<std::uint16_t>(i << 8);
            for (int b = 0; b < 8; ++b)
                crc = static_cast<std::uint16_t>((crc & 0x8000) ? (crc << 1) ^ 0x8005 : crc << 1);
            made[i] = crc;
        }
        return made;
    }();
    return table;
}

} // namespace

namespace {

std::uint16_t crc16_more(std::uint16_t crc, std::span<std::uint8_t const> bytes)
{
    auto const& table = crc16_table();
    for (std::uint8_t b : bytes)
        crc = static_cast<std::uint16_t>((crc << 8) ^ table[((crc >> 8) ^ b) & 0xFF]);
    return crc;
}

} // namespace

std::uint16_t flac_crc16(std::span<std::uint8_t const> bytes)
{
    return crc16_more(0, bytes);
}

std::optional<FlacStreamInfo> parse_flac_config(std::span<std::uint8_t const> c)
{
    auto streaminfo = [](std::span<std::uint8_t const> b) -> std::optional<FlacStreamInfo> {
        if (b.size() < 34)
            return std::nullopt;
        FlacStreamInfo info;
        info.min_block = (b[0] << 8) | b[1];
        info.max_block = (b[2] << 8) | b[3];
        info.min_frame = (b[4] << 16) | (b[5] << 8) | b[6];
        info.max_frame = (b[7] << 16) | (b[8] << 8) | b[9];
        info.sample_rate = (b[10] << 12) | (b[11] << 4) | (b[12] >> 4);
        info.channels = ((b[12] >> 1) & 7) + 1;
        info.bits = (((b[12] & 1) << 4) | (b[13] >> 4)) + 1;
        info.total_samples = (static_cast<std::uint64_t>(b[13] & 15) << 32) | (static_cast<std::uint64_t>(b[14]) << 24)
            | (static_cast<std::uint64_t>(b[15]) << 16) | (static_cast<std::uint64_t>(b[16]) << 8) | b[17];
        if (info.sample_rate == 0 || info.bits < 4 || info.max_block < 16)
            return std::nullopt;
        return info;
    };
    // The metadata blocks: the first is STREAMINFO.
    auto blocks = [&](std::span<std::uint8_t const> b) -> std::optional<FlacStreamInfo> {
        if (b.size() < 4 + 34 || (b[0] & 0x7F) != 0)
            return std::nullopt;
        return streaminfo(b.subspan(4));
    };
    if (c.size() >= 4 && std::memcmp(c.data(), "fLaC", 4) == 0)
        return blocks(c.subspan(4));
    if (c.size() == 34)
        return streaminfo(c);
    // MP4's dfLa: a full box's version and flags, then the blocks.
    if (c.size() >= 4 + 4 + 34 && c[0] == 0)
        return blocks(c.subspan(4));
    return blocks(c);
}

std::optional<FlacFrameHeader> parse_flac_frame_header(std::span<std::uint8_t const> b, FlacStreamInfo const* info)
{
    if (b.size() < 6 || b[0] != 0xFF || (b[1] & 0xFE) != 0xF8)
        return std::nullopt;
    FlacFrameHeader h;
    h.variable = b[1] & 1;
    int const size_code = b[2] >> 4;
    int const rate_code = b[2] & 15;
    h.channel_assignment = b[3] >> 4;
    int const bits_code = (b[3] >> 1) & 7;
    if (size_code == 0 || rate_code == 15 || h.channel_assignment > 10 || bits_code == 3 || (b[3] & 1))
        return std::nullopt;
    // The coded number: UTF-8's shape, up to seven bytes for 36 bits.
    std::size_t at = 4;
    int const lead = b[at];
    int extra = 0;
    std::uint64_t number = 0;
    if (lead < 0x80) {
        number = static_cast<std::uint64_t>(lead);
    } else if (lead >= 0xC0 && lead < 0xFE) {
        extra = lead >= 0xFC ? 5 : lead >= 0xF8 ? 4 : lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : 1;
        number = static_cast<std::uint64_t>(lead & (0x3F >> extra));
    } else if (lead == 0xFE) {
        extra = 6;
        number = 0;
    } else {
        return std::nullopt;
    }
    ++at;
    for (int i = 0; i < extra; ++i, ++at) {
        if (at >= b.size() || (b[at] & 0xC0) != 0x80)
            return std::nullopt;
        number = (number << 6) | (b[at] & 0x3F);
    }
    h.number = number;
    auto byte_at = [&](std::size_t i) -> std::optional<int> { return i < b.size() ? std::optional<int>(b[i]) : std::nullopt; };
    if (size_code == 1) {
        h.block_size = 192;
    } else if (size_code <= 5) {
        h.block_size = 576 << (size_code - 2);
    } else if (size_code == 6) {
        auto const v = byte_at(at++);
        if (!v)
            return std::nullopt;
        h.block_size = *v + 1;
    } else if (size_code == 7) {
        auto const hi = byte_at(at++), lo = byte_at(at++);
        if (!hi || !lo)
            return std::nullopt;
        h.block_size = ((*hi << 8) | *lo) + 1;
    } else {
        h.block_size = 256 << (size_code - 8);
    }
    static constexpr int rates[12] = { 0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000 };
    if (rate_code == 0) {
        if (!info)
            return std::nullopt;
        h.sample_rate = info->sample_rate;
    } else if (rate_code < 12) {
        h.sample_rate = rates[rate_code];
    } else if (rate_code == 12) {
        auto const v = byte_at(at++);
        if (!v)
            return std::nullopt;
        h.sample_rate = *v * 1000;
    } else {
        auto const hi = byte_at(at++), lo = byte_at(at++);
        if (!hi || !lo)
            return std::nullopt;
        h.sample_rate = ((*hi << 8) | *lo) * (rate_code == 14 ? 10 : 1);
    }
    static constexpr int depths[8] = { 0, 8, 12, 0, 16, 20, 24, 32 };
    if (bits_code == 0) {
        if (!info)
            return std::nullopt;
        h.bits = info->bits;
    } else {
        h.bits = depths[bits_code];
    }
    h.channels = h.channel_assignment < 8 ? h.channel_assignment + 1 : 2;
    if (at >= b.size() || h.sample_rate == 0)
        return std::nullopt;
    if (crc8(b.first(at)) != b[at])
        return std::nullopt;
    h.header_bytes = at + 1;
    return h;
}

// --- The stream ---------------------------------------------------------------------

bool FlacParser::sniff(std::span<std::uint8_t const> b)
{
    return b.size() >= 4 && std::memcmp(b.data(), "fLaC", 4) == 0;
}

void FlacParser::reset()
{
    m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(std::min(m_at, m_pending.size())));
    m_pending.clear();
    m_at = 0;
    restart_search();
}

std::optional<double> FlacParser::duration_seconds() const
{
    if (!m_info || m_info->total_samples == 0)
        return std::nullopt;
    return static_cast<double>(m_info->total_samples) / m_info->sample_rate;
}

bool FlacParser::append(std::span<std::uint8_t const> bytes)
{
    if (m_failed)
        return false;
    if (m_at > 0 && m_at >= m_pending.size() / 2) {
        m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(m_at));
        m_at = 0;
    }
    m_pending.insert(m_pending.end(), bytes.begin(), bytes.end());
    while (step()) {
    }
    return !m_failed;
}

// Where a frame begins in the stream, in samples: its own header says —
// the sample number in a stream of variable blocks, else the frame's, of
// blocks the size STREAMINFO gives. A frame passed over leaves the next
// where it belongs.
std::uint64_t FlacParser::first_sample(FlacFrameHeader const& header) const
{
    return header.variable ? header.number : header.number * static_cast<std::uint64_t>(m_info->max_block);
}

void FlacParser::emit(std::size_t size, FlacFrameHeader const& header)
{
    WebmFrame out;
    out.track = 1;
    m_samples = first_sample(header);
    out.time_ns = static_cast<std::int64_t>(m_samples * 1'000'000'000ull / static_cast<std::uint64_t>(m_info->sample_rate));
    out.duration_ns = static_cast<std::uint64_t>(header.block_size) * 1'000'000'000ull / static_cast<std::uint64_t>(m_info->sample_rate);
    out.key = true;
    out.data.assign(m_pending.begin() + static_cast<std::ptrdiff_t>(m_at), m_pending.begin() + static_cast<std::ptrdiff_t>(m_at + size));
    m_frames.push_back(std::move(out));
    m_samples += static_cast<std::uint64_t>(header.block_size);
    m_at += size;
    m_scanned = 0;
    restart_search();
}

bool FlacParser::step()
{
    std::size_t const available = m_pending.size() - m_at;
    std::uint8_t const* const p = m_pending.data() + m_at;
    if (m_skip > 0) {
        // A metadata block passed over as it comes, never held whole.
        std::size_t const n = std::min<std::size_t>(m_skip, available);
        m_at += n;
        m_skip -= n;
        if (m_skip == 0 && m_skip_was_last)
            m_metadata_done = true;
        restart_search();
        return n > 0;
    }
    if (!m_marker) {
        if (available < 4)
            return false;
        if (std::memcmp(p, "fLaC", 4) != 0) {
            m_failed = true;
            return false;
        }
        m_marker = true;
        m_at += 4;
        return true;
    }
    if (!m_metadata_done) {
        if (available < 4)
            return false;
        bool const last = (p[0] & 0x80) != 0;
        int const type = p[0] & 0x7F;
        std::size_t const length = (static_cast<std::size_t>(p[1]) << 16) | (static_cast<std::size_t>(p[2]) << 8) | p[3];
        if (type == 0) {
            if (available < 4 + length)
                return false;
            m_info = parse_flac_config(std::span(p + 4, std::min<std::size_t>(length, 34)));
            if (!m_info) {
                m_failed = true;
                return false;
            }
            m_track.number = 1;
            m_track.kind = WebmTrack::Kind::Audio;
            m_track.codec_id = "A_FLAC";
            m_track.codec_private.assign({ 'f', 'L', 'a', 'C', 0x80, 0, 0, 34 });
            m_track.codec_private.insert(m_track.codec_private.end(), p + 4, p + 4 + 34);
            m_track.sample_rate = m_info->sample_rate;
            m_track.channels = static_cast<std::uint32_t>(m_info->channels);
        } else if (!m_info) {
            m_failed = true; // STREAMINFO comes first
            return false;
        }
        // Another block (a seek table, tags, a picture) is passed over.
        m_at += 4;
        m_skip = length;
        m_skip_was_last = last;
        if (length == 0 && last)
            m_metadata_done = true;
        return true;
    }
    // A frame: its header here, and then where the next begins. A header is
    // 16 bytes at most, but a whole frame of silence can be shorter than that.
    std::optional<FlacFrameHeader> const header = parse_flac_frame_header(std::span(p, std::min<std::size_t>(available, 16)), &*m_info);
    if (!header) {
        if (available < 16)
            return false; // perhaps not all here yet
        ++m_at;
        restart_search();
        if (++m_scanned > 1024 * 1024)
            m_failed = true;
        return true;
    }
    // The longest a frame can be: STREAMINFO's largest, else every sample
    // stored verbatim, and room for the headers.
    std::size_t const longest = m_info->max_frame > 0 ? static_cast<std::size_t>(m_info->max_frame) + 64
                                                      : static_cast<std::size_t>(header->block_size) * static_cast<std::size_t>(header->channels)
                * static_cast<std::size_t>(header->bits + 1) / 8 + 1024;
    std::size_t const smallest = header->header_bytes + 2;
    std::size_t at = std::max(smallest, m_search);
    for (; at + 1 < available; ++at) {
        if (at > longest)
            break;
        if (p[at] != 0xFF || (p[at + 1] & 0xFE) != 0xF8)
            continue;
        std::optional<FlacFrameHeader> const next = parse_flac_frame_header(std::span(p + at, std::min<std::size_t>(available - at, 16)), &*m_info);
        if (!next) {
            if (available - at < 16)
                break; // perhaps not all here yet: looked at again from it
            continue;
        }
        // The CRC of the bytes before the candidate's last two, carried on.
        m_crc = crc16_more(m_crc, std::span(p + m_crc_at, at - 2 - m_crc_at));
        m_crc_at = at - 2;
        std::uint16_t const stored = static_cast<std::uint16_t>((p[at - 2] << 8) | p[at - 1]);
        if (m_crc != stored)
            continue;
        emit(at, *header);
        return true;
    }
    if (at > longest) {
        // No frame of any length the stream allows ends here: a damaged
        // frame, passed over to the next header, as players do.
        ++m_at;
        restart_search();
        return true;
    }
    m_search = at > 0 ? at - 1 : 0;
    // The last frame: everything left, when it ends the stream, its CRC-16
    // holds, and its subframes decode to end just before that CRC — a CRC
    // can hold over part of a frame by chance, its content cannot.
    if (m_info->total_samples > 0 && first_sample(*header) + static_cast<std::uint64_t>(header->block_size) >= m_info->total_samples && available >= smallest) {
        std::uint16_t const stored = static_cast<std::uint16_t>((p[available - 2] << 8) | p[available - 1]);
        if (flac_crc16(std::span(p, available - 2)) == stored) {
            if (!m_checker)
                m_checker.emplace(*m_info);
            std::vector<std::int32_t> scratch;
            if (m_checker->decode(std::span(p, available), scratch).ok && m_checker->last_frame_bytes() == available) {
                emit(available, *header);
                return true;
            }
        }
    }
    return false;
}

// --- The decoder -------------------------------------------------------------------

FlacDecoder::FlacDecoder(FlacStreamInfo const& info)
    : m_info(info)
{
}

namespace {

// The residual (RFC 9639 §9.2.7): Rice partitions, or raw bits in an
// escaped one, added to what the predictor says by the caller.
bool read_residual(Bits& bits, int block_size, int order, std::int64_t* out)
{
    int const method = static_cast<int>(bits.read(2));
    if (method > 1)
        return false;
    int const param_bits = method == 0 ? 4 : 5;
    int const escape = method == 0 ? 15 : 31;
    int const partition_order = static_cast<int>(bits.read(4));
    int const partitions = 1 << partition_order;
    if ((block_size >> partition_order) < order || (block_size % partitions) != 0)
        return false;
    int at = order;
    for (int partition = 0; partition < partitions; ++partition) {
        int const count = (block_size >> partition_order) - (partition == 0 ? order : 0);
        int const param = static_cast<int>(bits.read(param_bits));
        if (param == escape) {
            int const raw = static_cast<int>(bits.read(5));
            for (int i = 0; i < count; ++i)
                out[at++] = bits.read_signed(raw);
        } else {
            for (int i = 0; i < count; ++i) {
                std::uint64_t const q = bits.unary();
                if (q > (1u << 24))
                    return false;
                std::uint64_t const v = (q << param) | bits.read(param);
                out[at++] = static_cast<std::int64_t>(v >> 1) ^ -static_cast<std::int64_t>(v & 1);
            }
        }
        if (bits.overrun())
            return false;
    }
    return true;
}

bool read_subframe(Bits& bits, int block_size, int sample_bits, std::int64_t* out)
{
    if (bits.read(1) != 0)
        return false;
    int const type = static_cast<int>(bits.read(6));
    int wasted = 0;
    if (bits.read(1)) {
        wasted = static_cast<int>(bits.unary()) + 1;
        if (wasted >= sample_bits)
            return false;
    }
    int const depth = sample_bits - wasted;
    if (depth > 33 || depth < 1)
        return false;
    auto read_sample = [&]() -> std::int64_t {
        // Up to 33 bits (a side channel of 32-bit audio).
        if (depth <= 32) {
            if (depth == 32)
                return static_cast<std::int32_t>(bits.read(32));
            return bits.read_signed(depth);
        }
        std::uint64_t const hi = bits.read(1);
        std::uint64_t const lo = bits.read(32);
        std::int64_t const v = static_cast<std::int64_t>((hi << 32) | lo);
        return hi ? v - (std::int64_t(1) << 33) : v;
    };
    if (type == 0) {
        std::int64_t const value = read_sample();
        std::fill(out, out + block_size, value);
    } else if (type == 1) {
        for (int i = 0; i < block_size; ++i)
            out[i] = read_sample();
    } else if (type >= 8 && type <= 12) {
        int const order = type - 8;
        if (order > block_size)
            return false;
        for (int i = 0; i < order; ++i)
            out[i] = read_sample();
        if (!read_residual(bits, block_size, order, out))
            return false;
        for (int i = order; i < block_size; ++i) {
            std::int64_t prediction = 0;
            switch (order) {
            case 1: prediction = out[i - 1]; break;
            case 2: prediction = 2 * out[i - 1] - out[i - 2]; break;
            case 3: prediction = 3 * out[i - 1] - 3 * out[i - 2] + out[i - 3]; break;
            case 4: prediction = 4 * out[i - 1] - 6 * out[i - 2] + 4 * out[i - 3] - out[i - 4]; break;
            default: break;
            }
            out[i] += prediction;
        }
    } else if (type >= 32) {
        int const order = type - 31;
        if (order > block_size)
            return false;
        for (int i = 0; i < order; ++i)
            out[i] = read_sample();
        int const precision = static_cast<int>(bits.read(4)) + 1;
        if (precision == 16)
            return false;
        int const shift = bits.read_signed(5);
        if (shift < 0)
            return false;
        std::int64_t coefficients[32];
        for (int i = 0; i < order; ++i)
            coefficients[i] = bits.read_signed(precision);
        if (!read_residual(bits, block_size, order, out))
            return false;
        for (int i = order; i < block_size; ++i) {
            std::int64_t sum = 0;
            for (int j = 0; j < order; ++j)
                sum += coefficients[j] * out[i - 1 - j];
            out[i] += sum >> shift;
        }
    } else {
        return false;
    }
    if (wasted > 0) {
        for (int i = 0; i < block_size; ++i)
            out[i] = static_cast<std::int64_t>(static_cast<std::uint64_t>(out[i]) << wasted);
    }
    return !bits.overrun();
}

} // namespace

FlacDecoder::Result FlacDecoder::decode(std::span<std::uint8_t const> frame, std::vector<std::int32_t>& out)
{
    Result result;
    std::optional<FlacFrameHeader> const header = parse_flac_frame_header(frame.first(std::min<std::size_t>(frame.size(), 16)), &m_info);
    if (!header)
        return result;
    result.channels = header->channels;
    result.sample_rate = header->sample_rate;
    result.frames = header->block_size;
    result.bits = header->bits;
    std::size_t const start = out.size();
    m_last_bytes = 0;
    out.resize(start + static_cast<std::size_t>(header->block_size * header->channels), 0);
    if (frame.size() < header->header_bytes + 2 || flac_crc16(frame.first(frame.size() - 2)) != ((frame[frame.size() - 2] << 8) | frame.back()))
        return result; // damaged: silence stands in
    Bits bits(frame.subspan(header->header_bytes));
    int const n = header->block_size;
    for (int ch = 0; ch < header->channels; ++ch) {
        int depth = header->bits;
        // The side channel carries one more bit.
        if ((header->channel_assignment == 8 && ch == 1) || (header->channel_assignment == 9 && ch == 0)
            || (header->channel_assignment == 10 && ch == 1))
            ++depth;
        m_channels[ch].assign(static_cast<std::size_t>(n), 0);
        if (!read_subframe(bits, n, depth, m_channels[ch].data()))
            return result;
    }
    bits.align();
    m_last_bytes = header->header_bytes + bits.byte_position() + 2;
    std::int64_t* const a = m_channels[0].data();
    std::int64_t* const b = header->channels > 1 ? m_channels[1].data() : nullptr;
    switch (header->channel_assignment) {
    case 8: // left, side
        for (int i = 0; i < n; ++i)
            b[i] = a[i] - b[i];
        break;
    case 9: // side, right
        for (int i = 0; i < n; ++i)
            a[i] = a[i] + b[i];
        break;
    case 10: // mid, side
        for (int i = 0; i < n; ++i) {
            std::int64_t const mid = (a[i] * 2) | (b[i] & 1);
            std::int64_t const side = b[i];
            a[i] = (mid + side) >> 1;
            b[i] = (mid - side) >> 1;
        }
        break;
    default: break;
    }
    for (int i = 0; i < n; ++i)
        for (int ch = 0; ch < header->channels; ++ch)
            out[start + static_cast<std::size_t>(i * header->channels + ch)] = static_cast<std::int32_t>(m_channels[ch][static_cast<std::size_t>(i)]);
    result.ok = true;
    return result;
}

FlacDecoder::Result FlacDecoder::decode(std::span<std::uint8_t const> frame, std::vector<float>& out)
{
    m_scratch.clear();
    Result const result = decode(frame, m_scratch);
    float const scale = result.bits > 0 ? 1.0f / static_cast<float>(std::uint64_t(1) << (result.bits - 1)) : 0.0f;
    std::size_t const start = out.size();
    out.resize(start + m_scratch.size());
    for (std::size_t i = 0; i < m_scratch.size(); ++i)
        out[start + i] = static_cast<float>(m_scratch[i]) * scale;
    return result;
}

}
