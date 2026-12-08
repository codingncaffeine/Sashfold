#include "media/Mp3.h"

#include "media/Mp3Data.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>

namespace sashfold::media {

namespace {

constexpr int bitrates_mpeg1[15] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 };
constexpr int bitrates_lsf[15] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 };
constexpr int sample_rates[3][3] = { { 44100, 48000, 32000 }, { 22050, 24000, 16000 }, { 11025, 12000, 8000 } };

// The scalefactor bands (ISO/IEC 11172-3 Table 3-B.8, 13818-3 Table B.2
// and MPEG-2.5's), by sampling rate in the order of sample_rates: where
// each long band and each short window's band begins.
struct Bands {
    int l[23];
    int s[14];
};
constexpr Bands bands[9] = {
    { { 0, 4, 8, 12, 16, 20, 24, 30, 36, 44, 52, 62, 74, 90, 110, 134, 162, 196, 238, 288, 342, 418, 576 },
        { 0, 4, 8, 12, 16, 22, 30, 40, 52, 66, 84, 106, 136, 192 } },
    { { 0, 4, 8, 12, 16, 20, 24, 30, 36, 42, 50, 60, 72, 88, 106, 128, 156, 190, 230, 276, 330, 384, 576 },
        { 0, 4, 8, 12, 16, 22, 28, 38, 50, 64, 80, 100, 126, 192 } },
    { { 0, 4, 8, 12, 16, 20, 24, 30, 36, 44, 54, 66, 82, 102, 126, 156, 194, 240, 296, 364, 448, 550, 576 },
        { 0, 4, 8, 12, 16, 22, 30, 42, 58, 78, 104, 138, 180, 192 } },
    { { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576 },
        { 0, 4, 8, 12, 18, 24, 32, 42, 56, 74, 100, 132, 174, 192 } },
    { { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 114, 136, 162, 194, 232, 278, 330, 394, 464, 540, 576 },
        { 0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 136, 180, 192 } },
    { { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576 },
        { 0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192 } },
    { { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576 },
        { 0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192 } },
    { { 0, 6, 12, 18, 24, 30, 36, 44, 54, 66, 80, 96, 116, 140, 168, 200, 238, 284, 336, 396, 464, 522, 576 },
        { 0, 4, 8, 12, 18, 26, 36, 48, 62, 80, 104, 134, 174, 192 } },
    { { 0, 12, 24, 36, 48, 60, 72, 88, 108, 132, 160, 192, 232, 280, 336, 400, 476, 566, 568, 570, 572, 574, 576 },
        { 0, 8, 16, 24, 36, 52, 72, 96, 124, 160, 162, 164, 166, 192 } },
};

constexpr int pretab[22] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 3, 2, 0 };
constexpr int slen1[16] = { 0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4 };
constexpr int slen2[16] = { 0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3 };
// MPEG-2's scalefactor partitions (13818-3 Table B.3): bands in each of
// the four parts, by the compression's range and the block kind (long,
// short, mixed).
constexpr int lsf_partitions[6][3][4] = {
    { { 6, 5, 5, 5 }, { 9, 9, 9, 9 }, { 6, 9, 9, 9 } },
    { { 6, 5, 7, 3 }, { 9, 9, 12, 6 }, { 6, 9, 12, 6 } },
    { { 11, 10, 0, 0 }, { 18, 18, 0, 0 }, { 15, 18, 0, 0 } },
    { { 7, 7, 7, 0 }, { 12, 12, 12, 0 }, { 6, 15, 12, 0 } },
    { { 6, 6, 6, 3 }, { 12, 9, 9, 6 }, { 6, 12, 9, 6 } },
    { { 8, 8, 5, 0 }, { 15, 12, 9, 0 }, { 6, 18, 9, 0 } },
};

// The tables the decoder computes once: |x|^(4/3) for every value a line
// can carry, the IMDCT's cosines and windows, the filterbank's matrix,
// the alias butterflies and intensity stereo's ratios.
struct Tables {
    std::vector<float> pow43;
    float imdct_long[18][36];
    float imdct_short[6][12];
    float windows[4][36];
    float window_short[12];
    float synthesis[64][32];
    float cs[8], ca[8];
    float is_left[7], is_right[7];
    // Huffman trees by book: a node is two children; a child below zero is
    // the leaf ~value.
    std::vector<std::array<std::int16_t, 2>> trees[34];

    Tables()
    {
        pow43.resize(8207);
        for (std::size_t i = 0; i < pow43.size(); ++i)
            pow43[i] = static_cast<float>(std::pow(static_cast<double>(i), 4.0 / 3.0));
        double const pi = std::numbers::pi;
        for (int k = 0; k < 18; ++k)
            for (int i = 0; i < 36; ++i)
                imdct_long[k][i] = static_cast<float>(std::cos(pi / 72.0 * (2 * i + 1 + 18) * (2 * k + 1)));
        for (int k = 0; k < 6; ++k)
            for (int i = 0; i < 12; ++i)
                imdct_short[k][i] = static_cast<float>(std::cos(pi / 24.0 * (2 * i + 1 + 6) * (2 * k + 1)));
        for (int i = 0; i < 36; ++i) {
            double const normal = std::sin(pi / 36.0 * (i + 0.5));
            windows[0][i] = static_cast<float>(normal);
            // Start: the long window's rise, flat, the short window's fall, nothing.
            windows[1][i] = static_cast<float>(i < 18 ? normal : i < 24 ? 1.0 : i < 30 ? std::sin(pi / 12.0 * (i - 18 + 0.5)) : 0.0);
            windows[2][i] = 0; // short blocks have their own
            // Stop: nothing, the short window's rise, flat, the long window's fall.
            windows[3][i] = static_cast<float>(i < 6 ? 0.0 : i < 12 ? std::sin(pi / 12.0 * (i - 6 + 0.5)) : i < 18 ? 1.0 : normal);
        }
        for (int i = 0; i < 12; ++i)
            window_short[i] = static_cast<float>(std::sin(pi / 12.0 * (i + 0.5)));
        for (int i = 0; i < 64; ++i)
            for (int k = 0; k < 32; ++k)
                synthesis[i][k] = static_cast<float>(std::cos((16 + i) * (2 * k + 1) * pi / 64.0));
        constexpr double ci[8] = { -0.6, -0.535, -0.33, -0.185, -0.095, -0.041, -0.0142, -0.0037 };
        for (int i = 0; i < 8; ++i) {
            double const root = std::sqrt(1.0 + ci[i] * ci[i]);
            cs[i] = static_cast<float>(1.0 / root);
            ca[i] = static_cast<float>(ci[i] / root);
        }
        for (int p = 0; p < 7; ++p) {
            if (p == 6) {
                is_left[p] = 1;
                is_right[p] = 0;
                continue;
            }
            double const ratio = std::tan(p * pi / 12.0);
            is_left[p] = static_cast<float>(ratio / (1.0 + ratio));
            is_right[p] = static_cast<float>(1.0 / (1.0 + ratio));
        }
        for (int book = 0; book < 34; ++book) {
            mp3_data::Codebook const& cb = mp3_data::codebooks[book];
            if (cb.entries == nullptr)
                continue;
            auto& tree = trees[book];
            tree.push_back({ 0, 0 });
            for (int e = 0; e < cb.count; ++e) {
                mp3_data::HuffmanEntry const& entry = cb.entries[e];
                int node = 0;
                for (int b = entry.length - 1; b >= 0; --b) {
                    int const bit = (entry.code >> b) & 1;
                    if (b == 0) {
                        tree[static_cast<std::size_t>(node)][static_cast<std::size_t>(bit)] = static_cast<std::int16_t>(~entry.value);
                        break;
                    }
                    std::int16_t next = tree[static_cast<std::size_t>(node)][static_cast<std::size_t>(bit)];
                    if (next <= 0) {
                        next = static_cast<std::int16_t>(tree.size());
                        tree.push_back({ 0, 0 });
                        tree[static_cast<std::size_t>(node)][static_cast<std::size_t>(bit)] = next;
                    }
                    node = next;
                }
            }
        }
    }
};

Tables const& tables()
{
    static Tables const made;
    return made;
}

// Bits most significant first; past the end, zeros.
class Bits {
public:
    Bits(std::uint8_t const* data, std::size_t size, std::size_t at = 0)
        : m_data(data)
        , m_bits(size * 8)
        , m_at(at)
    {
    }
    std::uint32_t read(int count)
    {
        std::uint32_t value = 0;
        for (int i = 0; i < count; ++i)
            value = (value << 1) | bit();
        return value;
    }
    std::uint32_t bit()
    {
        std::uint32_t const b = m_at < m_bits ? (m_data[m_at >> 3] >> (7 - (m_at & 7))) & 1u : 0u;
        ++m_at;
        return b;
    }
    std::size_t position() const { return m_at; }
    void seek(std::size_t at) { m_at = at; }

private:
    std::uint8_t const* m_data;
    std::size_t m_bits;
    std::size_t m_at;
};

int huffman_value(Bits& bits, std::vector<std::array<std::int16_t, 2>> const& tree)
{
    int node = 0;
    for (int depth = 0; depth < 32; ++depth) {
        std::int16_t const next = tree[static_cast<std::size_t>(node)][bits.bit()];
        if (next < 0)
            return ~next;
        if (next == 0)
            return 0;
        node = next;
    }
    return 0;
}

int rate_index(MpegAudioHeader const& h)
{
    for (int v = 0; v < 3; ++v)
        for (int r = 0; r < 3; ++r)
            if (sample_rates[v][r] == h.sample_rate && v + 1 == h.version)
                return v * 3 + r;
    return 0;
}

} // namespace

std::optional<MpegAudioHeader> parse_mpeg_audio_header(std::span<std::uint8_t const> b)
{
    if (b.size() < 4 || b[0] != 0xFF || (b[1] & 0xE0) != 0xE0)
        return std::nullopt;
    int const version_bits = (b[1] >> 3) & 3;
    int const layer_bits = (b[1] >> 1) & 3;
    int const bitrate_index = b[2] >> 4;
    int const rate_bits = (b[2] >> 2) & 3;
    if (version_bits == 1 || layer_bits != 1 || bitrate_index == 0 || bitrate_index == 15 || rate_bits == 3)
        return std::nullopt;
    MpegAudioHeader h;
    h.version = version_bits == 3 ? 1 : version_bits == 2 ? 2 : 3;
    h.layer = 3;
    h.crc = (b[1] & 1) == 0;
    h.bitrate = (h.version == 1 ? bitrates_mpeg1 : bitrates_lsf)[bitrate_index] * 1000;
    h.sample_rate = sample_rates[h.version - 1][rate_bits];
    h.padding = (b[2] >> 1) & 1;
    h.mode = b[3] >> 6;
    h.mode_extension = (b[3] >> 4) & 3;
    h.samples = h.version == 1 ? 1152 : 576;
    h.frame_bytes = (h.version == 1 ? 144 : 72) * h.bitrate / h.sample_rate + (h.padding ? 1 : 0);
    return h;
}

std::optional<AdtsHeader> parse_adts_header(std::span<std::uint8_t const> b)
{
    // syncword 0xFFF, the ID (either), layer 00.
    if (b.size() < 7 || b[0] != 0xFF || (b[1] & 0xF6) != 0xF0)
        return std::nullopt;
    static constexpr int rates[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
    AdtsHeader h;
    bool const crc = (b[1] & 1) == 0;
    h.object_type = (b[2] >> 6) + 1;
    h.sample_rate_index = (b[2] >> 2) & 15;
    h.channel_configuration = ((b[2] & 1) << 2) | (b[3] >> 6);
    h.frame_bytes = ((b[3] & 3) << 11) | (b[4] << 3) | (b[5] >> 5);
    h.blocks = (b[6] & 3) + 1;
    h.header_bytes = crc ? 9 : 7;
    if (h.sample_rate_index > 12 || h.channel_configuration == 0 || h.frame_bytes <= h.header_bytes)
        return std::nullopt;
    h.sample_rate = rates[h.sample_rate_index];
    return h;
}

std::optional<MpegAudioInfo> read_mpeg_audio_info(std::span<std::uint8_t const> frame, MpegAudioHeader const& h)
{
    auto be32 = [&](std::size_t at) -> std::uint32_t {
        return (std::uint32_t(frame[at]) << 24) | (std::uint32_t(frame[at + 1]) << 16) | (std::uint32_t(frame[at + 2]) << 8) | frame[at + 3];
    };
    // Xing and Info stand after the side information.
    std::size_t const side = h.version == 1 ? (h.channels() == 1 ? 17 : 32) : (h.channels() == 1 ? 9 : 17);
    std::size_t at = 4 + side;
    if (frame.size() >= at + 8 && (std::memcmp(frame.data() + at, "Xing", 4) == 0 || std::memcmp(frame.data() + at, "Info", 4) == 0)) {
        MpegAudioInfo info;
        std::uint32_t const flags = be32(at + 4);
        std::size_t p = at + 8;
        if ((flags & 1) && frame.size() >= p + 4) {
            info.frames = be32(p);
            p += 4;
        }
        if ((flags & 2) && frame.size() >= p + 4) {
            info.bytes = be32(p);
            p += 4;
        }
        if (flags & 4)
            p += 100; // the seek table
        if (flags & 8)
            p += 4; // quality
        // LAME's tag: 9 bytes of version, then the delay and padding as two
        // twelve-bit numbers 21 bytes in.
        if (frame.size() >= p + 24 && (std::memcmp(frame.data() + p, "LAME", 4) == 0 || std::memcmp(frame.data() + p, "Lavc", 4) == 0 || std::memcmp(frame.data() + p, "Lavf", 4) == 0)) {
            std::size_t const d = p + 21;
            info.encoder_delay = (frame[d] << 4) | (frame[d + 1] >> 4);
            info.encoder_padding = ((frame[d + 1] & 0x0F) << 8) | frame[d + 2];
        }
        return info;
    }
    // VBRI stands 32 bytes after the header.
    if (frame.size() >= 4 + 32 + 18 && std::memcmp(frame.data() + 36, "VBRI", 4) == 0) {
        MpegAudioInfo info;
        info.bytes = be32(36 + 10);
        info.frames = be32(36 + 14);
        return info;
    }
    return std::nullopt;
}

// --- The stream ---------------------------------------------------------------------

bool MpegAudioParser::sniff(std::span<std::uint8_t const> b)
{
    if (b.size() >= 3 && b[0] == 'I' && b[1] == 'D' && b[2] == '3')
        return true;
    return parse_mpeg_audio_header(b).has_value() || parse_adts_header(b).has_value();
}

void MpegAudioParser::reset()
{
    m_consumed += m_pending.size();
    m_pending.clear();
    m_at = 0;
}

bool MpegAudioParser::append(std::span<std::uint8_t const> bytes)
{
    if (m_at > 0 && m_at >= m_pending.size() / 2) {
        m_pending.erase(m_pending.begin(), m_pending.begin() + static_cast<std::ptrdiff_t>(m_at));
        m_consumed += m_at;
        m_at = 0;
    }
    m_pending.insert(m_pending.end(), bytes.begin(), bytes.end());
    while (step()) {
    }
    // Searched a good way without finding a frame: not MPEG audio.
    return m_locked || m_scanned < 256 * 1024;
}

std::optional<double> MpegAudioParser::duration_seconds() const
{
    if (!m_locked || !m_info || !m_info->frames || m_header.sample_rate == 0)
        return std::nullopt;
    return static_cast<double>(*m_info->frames) * m_header.samples / m_header.sample_rate;
}

std::optional<double> MpegAudioParser::duration_for_size(std::uint64_t total) const
{
    if (!m_locked || total <= m_first_offset)
        return std::nullopt;
    if (m_adts) {
        // ADTS says no bit rate: the frames read so far give the bytes a
        // second of the stream takes.
        if (m_frame_count == 0 || m_frame_bytes_seen == 0)
            return std::nullopt;
        double const seconds_seen = static_cast<double>(m_frame_count) * 1024.0 / m_adts_header.sample_rate;
        return static_cast<double>(total - m_first_offset) * seconds_seen / static_cast<double>(m_frame_bytes_seen);
    }
    if (m_header.bitrate == 0)
        return std::nullopt;
    return static_cast<double>(total - m_first_offset) * 8.0 / m_header.bitrate;
}

bool MpegAudioParser::step()
{
    std::size_t const available = m_pending.size() - m_at;
    std::uint8_t const* const p = m_pending.data() + m_at;
    if (m_skip > 0) {
        std::size_t const n = static_cast<std::size_t>(std::min<std::uint64_t>(m_skip, available));
        m_at += n;
        m_skip -= n;
        return n > 0;
    }
    if (available < 4)
        return false;
    // An ID3v2 tag: ten bytes of header, a size in seven-bit bytes, and a
    // footer of ten more when its flag says.
    if (p[0] == 'I' && p[1] == 'D' && p[2] == '3') {
        if (available < 10)
            return false;
        if (p[3] != 0xFF && p[4] != 0xFF && !((p[6] | p[7] | p[8] | p[9]) & 0x80)) {
            std::uint64_t const size = (std::uint64_t(p[6]) << 21) | (std::uint64_t(p[7]) << 14) | (std::uint64_t(p[8]) << 7) | p[9];
            m_skip = 10 + size + ((p[5] & 0x10) ? 10 : 0);
            return true;
        }
    }
    std::optional<MpegAudioHeader> const header = m_locked && m_adts ? std::nullopt : parse_mpeg_audio_header(std::span(p, 4));
    if (!header && (!m_locked || m_adts)) {
        if (available < 7)
            return false;
        if (std::optional<AdtsHeader> const adts = parse_adts_header(std::span(p, 7)))
            return step_adts(*adts);
    }
    bool fits = header.has_value();
    if (fits && m_locked)
        fits = header->version == m_header.version && header->sample_rate == m_header.sample_rate;
    if (!fits) {
        ++m_at;
        ++m_scanned;
        return true;
    }
    std::size_t const size = static_cast<std::size_t>(header->frame_bytes);
    if (available < size)
        return false;
    if (!m_locked) {
        // Before the stream is known, a frame counts only when another of
        // the same kind follows it: four bytes of anything can look like a
        // header.
        if (available < size + 4)
            return false;
        std::optional<MpegAudioHeader> const next = parse_mpeg_audio_header(std::span(p + size, 4));
        if (!next || next->version != header->version || next->sample_rate != header->sample_rate) {
            ++m_at;
            ++m_scanned;
            return true;
        }
        m_locked = true;
        m_header = *header;
        m_first_offset = m_consumed + m_at;
        m_track.number = 1;
        m_track.kind = WebmTrack::Kind::Audio;
        m_track.codec_id = "A_MPEG/L3";
        m_track.sample_rate = header->sample_rate;
        m_track.channels = static_cast<std::uint32_t>(header->channels());
        m_track.default_duration_ns = static_cast<std::uint64_t>(header->samples) * 1'000'000'000ull / static_cast<std::uint64_t>(header->sample_rate);
    }
    std::span<std::uint8_t const> const frame(p, size);
    m_at += size;
    if (m_first) {
        m_first = false;
        // The encoder's own frame carries its count and is not played.
        if (std::optional<MpegAudioInfo> info = read_mpeg_audio_info(frame, *header)) {
            m_info = info;
            m_first_offset = m_consumed + m_at;
            return true;
        }
    }
    WebmFrame out;
    out.track = 1;
    out.time_ns = static_cast<std::int64_t>(m_frame_count * static_cast<std::uint64_t>(header->samples) * 1'000'000'000ull / static_cast<std::uint64_t>(header->sample_rate));
    out.duration_ns = static_cast<std::uint64_t>(header->samples) * 1'000'000'000ull / static_cast<std::uint64_t>(header->sample_rate);
    out.key = true;
    out.data.assign(frame.begin(), frame.end());
    m_frames.push_back(std::move(out));
    ++m_frame_count;
    m_frame_bytes_seen += size;
    return true;
}

// An ADTS frame at the read position: as a Layer III frame is taken, its
// raw block handed on without the header. A frame of several blocks (rare:
// broadcast streams) is passed over, as their positions are not given
// without a CRC.
bool MpegAudioParser::step_adts(AdtsHeader const& header)
{
    std::size_t const available = m_pending.size() - m_at;
    std::uint8_t const* const p = m_pending.data() + m_at;
    std::size_t const size = static_cast<std::size_t>(header.frame_bytes);
    if (m_locked && (header.sample_rate != m_adts_header.sample_rate || header.object_type != m_adts_header.object_type)) {
        ++m_at;
        ++m_scanned;
        return true;
    }
    if (available < size)
        return false;
    if (!m_locked) {
        if (available < size + 7)
            return false;
        std::optional<AdtsHeader> const next = parse_adts_header(std::span(p + size, 7));
        if (!next || next->sample_rate != header.sample_rate || next->object_type != header.object_type) {
            ++m_at;
            ++m_scanned;
            return true;
        }
        m_locked = true;
        m_adts = true;
        m_adts_header = header;
        m_first_offset = m_consumed + m_at;
        m_track.number = 1;
        m_track.kind = WebmTrack::Kind::Audio;
        m_track.codec_id = "A_AAC";
        // The AudioSpecificConfig the header implies (14496-3 §1.6.2.1):
        // the object type, the rate's index, the layout, and a plain
        // GASpecificConfig.
        int const object = header.object_type;
        m_track.codec_private = { static_cast<std::uint8_t>((object << 3) | (header.sample_rate_index >> 1)),
            static_cast<std::uint8_t>(((header.sample_rate_index & 1) << 7) | (header.channel_configuration << 3)) };
        m_track.sample_rate = header.sample_rate;
        m_track.channels = static_cast<std::uint32_t>(header.channel_configuration == 7 ? 8 : header.channel_configuration);
        m_track.default_duration_ns = 1024ull * 1'000'000'000ull / static_cast<std::uint64_t>(header.sample_rate);
    }
    m_at += size;
    m_first = false;
    if (header.blocks != 1)
        return true;
    WebmFrame out;
    out.track = 1;
    out.time_ns = static_cast<std::int64_t>(m_frame_count * 1024ull * 1'000'000'000ull / static_cast<std::uint64_t>(header.sample_rate));
    out.duration_ns = 1024ull * 1'000'000'000ull / static_cast<std::uint64_t>(header.sample_rate);
    out.key = true;
    out.data.assign(p + header.header_bytes, p + size);
    m_frames.push_back(std::move(out));
    ++m_frame_count;
    m_frame_bytes_seen += size;
    return true;
}

// --- The decoder -------------------------------------------------------------------

Mp3Decoder::Mp3Decoder()
{
    (void)tables();
}

void Mp3Decoder::reset()
{
    m_reservoir.clear();
    for (auto& o : m_overlap)
        o.fill(0);
    for (auto& v : m_v)
        v.fill(0);
    m_v_offset[0] = m_v_offset[1] = 0;
}

Mp3Decoder::Result Mp3Decoder::decode(std::span<std::uint8_t const> frame, std::vector<float>& out)
{
    Result result;
    std::optional<MpegAudioHeader> const header = parse_mpeg_audio_header(frame);
    if (!header || frame.size() < 4)
        return result;
    MpegAudioHeader const& h = *header;
    int const channels = h.channels();
    int const granules = h.lsf() ? 1 : 2;
    result.channels = channels;
    result.sample_rate = h.sample_rate;
    result.frames = h.samples;
    if (m_rate != h.sample_rate) {
        if (m_rate != 0)
            reset();
        m_rate = h.sample_rate;
    }
    std::size_t const start = out.size();
    std::size_t const side_bytes = h.version == 1 ? (channels == 1 ? 17 : 32) : (channels == 1 ? 9 : 17);
    std::size_t const side_at = 4 + (h.crc ? 2 : 0);
    if (frame.size() < side_at + side_bytes) {
        out.resize(start + static_cast<std::size_t>(h.samples * channels), 0.0f);
        return result;
    }

    // The side information (§2.4.1.7).
    SideInfo side;
    Bits bits(frame.data() + side_at, side_bytes);
    if (h.lsf()) {
        side.main_data_begin = static_cast<int>(bits.read(8));
        bits.read(channels == 1 ? 1 : 2);
    } else {
        side.main_data_begin = static_cast<int>(bits.read(9));
        bits.read(channels == 1 ? 5 : 3);
        for (int ch = 0; ch < channels; ++ch)
            for (int band = 0; band < 4; ++band)
                side.scfsi[ch][band] = bits.bit();
    }
    bool broken = false;
    for (int gr = 0; gr < granules; ++gr) {
        for (int ch = 0; ch < channels; ++ch) {
            Granule& g = side.granules[gr][ch];
            g.part2_3_length = static_cast<int>(bits.read(12));
            g.big_values = static_cast<int>(bits.read(9));
            g.global_gain = static_cast<int>(bits.read(8));
            g.scalefac_compress = static_cast<int>(bits.read(h.lsf() ? 9 : 4));
            g.window_switching = bits.bit();
            if (g.window_switching) {
                g.block_type = static_cast<int>(bits.read(2));
                g.mixed = bits.bit();
                for (int i = 0; i < 2; ++i)
                    g.table_select[i] = static_cast<int>(bits.read(5));
                for (int i = 0; i < 3; ++i)
                    g.subblock_gain[i] = static_cast<int>(bits.read(3));
                // A switched block's regions are implied: the first ends
                // with long band 8 (or 36 lines of short blocks), the second
                // runs to the end.
                g.region0_count = g.block_type == 2 ? 8 : 7;
                g.region1_count = 20 - g.region0_count;
                if (g.block_type == 0)
                    broken = true;
            } else {
                for (int i = 0; i < 3; ++i)
                    g.table_select[i] = static_cast<int>(bits.read(5));
                g.region0_count = static_cast<int>(bits.read(4));
                g.region1_count = static_cast<int>(bits.read(3));
            }
            if (!h.lsf())
                g.preflag = bits.bit();
            g.scalefac_scale = bits.bit();
            g.count1_table = bits.bit();
            if (g.big_values > 288)
                broken = true;
        }
    }

    // The main data: what earlier frames left in the reservoir, then this
    // frame's own.
    std::size_t const main_at = side_at + side_bytes;
    std::span<std::uint8_t const> const own = frame.subspan(std::min(main_at, frame.size()));
    bool const reachable = static_cast<std::size_t>(side.main_data_begin) <= m_reservoir.size();
    std::vector<std::uint8_t> main;
    if (reachable && !broken) {
        main.assign(m_reservoir.end() - side.main_data_begin, m_reservoir.end());
        main.insert(main.end(), own.begin(), own.end());
    }
    m_reservoir.insert(m_reservoir.end(), own.begin(), own.end());
    if (m_reservoir.size() > 4096)
        m_reservoir.erase(m_reservoir.begin(), m_reservoir.end() - 1024);
    if (!reachable || broken) {
        // Data from before the first frame read (a seek, a stream cut in):
        // silence for what cannot be read, the filters left as they are.
        out.resize(start + static_cast<std::size_t>(h.samples * channels), 0.0f);
        return result;
    }
    out.resize(start + static_cast<std::size_t>(h.samples * channels), 0.0f);
    std::size_t bit = 0;
    for (int gr = 0; gr < granules; ++gr)
        decode_granule(h, side, gr, main, bit, out);
    result.ok = true;
    return result;
}

void Mp3Decoder::decode_granule(MpegAudioHeader const& h, SideInfo const& side, int gr, std::vector<std::uint8_t> const& main, std::size_t& bit, std::vector<float>& out)
{
    Tables const& t = tables();
    int const channels = h.channels();
    Bands const& sfb = bands[rate_index(h)];
    std::array<std::array<float, 576>, 2> xr {};
    int nonzero[2] = { 0, 0 }; // lines up to the last that is not zero
    Scalefactors scalefactors[2];
    bool const intensity = h.mode == 1 && (h.mode_extension & 1);
    bool const middle_side = h.mode == 1 && (h.mode_extension & 2);

    for (int ch = 0; ch < channels; ++ch) {
        Granule const& g = side.granules[gr][ch];
        Bits bits(main.data(), main.size(), bit);
        std::size_t const end = bit + static_cast<std::size_t>(g.part2_3_length);
        Scalefactors& sf = scalefactors[ch];
        bool const short_blocks = g.window_switching && g.block_type == 2;
        bool preflag = g.preflag;

        // Scalefactors (§2.4.2.7; 13818-3 §2.4.3.2 for the lower rates).
        if (!h.lsf()) {
            int const s1 = slen1[g.scalefac_compress];
            int const s2 = slen2[g.scalefac_compress];
            if (short_blocks) {
                int first = 0;
                if (g.mixed) {
                    for (int b = 0; b < 8; ++b)
                        sf.l[b] = static_cast<int>(bits.read(s1));
                    first = 3;
                }
                for (int b = first; b < 12; ++b)
                    for (int w = 0; w < 3; ++w)
                        sf.s[w][b] = static_cast<int>(bits.read(b < 6 ? s1 : s2));
            } else {
                constexpr int groups[5] = { 0, 6, 11, 16, 21 };
                for (int part = 0; part < 4; ++part) {
                    bool const shared = gr == 1 && side.scfsi[ch][part];
                    for (int b = groups[part]; b < groups[part + 1]; ++b)
                        sf.l[b] = shared ? m_scalefactors[ch].l[b] : static_cast<int>(bits.read(part < 2 ? s1 : s2));
                }
            }
            if (gr == 0)
                m_scalefactors[ch] = sf;
        } else {
            int slen[4] = {};
            int range = 0;
            preflag = false;
            int const c = g.scalefac_compress;
            if (intensity && ch == 1) {
                int const ic = c >> 1;
                if (ic < 180) {
                    slen[0] = ic / 36;
                    slen[1] = (ic % 36) / 6;
                    slen[2] = (ic % 36) % 6;
                    range = 3;
                } else if (ic < 244) {
                    int const r = ic - 180;
                    slen[0] = (r & 63) >> 4;
                    slen[1] = (r & 15) >> 2;
                    slen[2] = r & 3;
                    range = 4;
                } else {
                    int const r = ic - 244;
                    slen[0] = r / 3;
                    slen[1] = r % 3;
                    range = 5;
                }
            } else if (c < 400) {
                slen[0] = (c >> 4) / 5;
                slen[1] = (c >> 4) % 5;
                slen[2] = (c & 15) >> 2;
                slen[3] = c & 3;
                range = 0;
            } else if (c < 500) {
                int const r = c - 400;
                slen[0] = (r >> 2) / 5;
                slen[1] = (r >> 2) % 5;
                slen[2] = r & 3;
                range = 1;
            } else {
                int const r = c - 500;
                slen[0] = r / 3;
                slen[1] = r % 3;
                range = 2;
                preflag = true;
            }
            int const kind = short_blocks ? (g.mixed ? 2 : 1) : 0;
            int values[54] = {};
            int k = 0;
            for (int part = 0; part < 4; ++part)
                for (int n = 0; n < lsf_partitions[range][kind][part]; ++n, ++k)
                    values[k] = slen[part] ? static_cast<int>(bits.read(slen[part])) : 0;
            k = 0;
            if (!short_blocks) {
                for (int b = 0; b < 21; ++b, ++k)
                    sf.l[b] = values[k];
            } else {
                int first = 0;
                if (g.mixed) {
                    for (int b = 0; b < 6; ++b, ++k)
                        sf.l[b] = values[k];
                    first = 3;
                }
                for (int b = first; b < 12; ++b)
                    for (int w = 0; w < 3; ++w, ++k)
                        sf.s[w][b] = values[k];
            }
        }

        // The Huffman-coded lines (§2.4.2.7 huffmancodebits).
        int is[576] = {};
        int region1 = 0, region2 = 0;
        if (g.window_switching) {
            // Short blocks: the first three short bands' lines (36, or 72 at
            // MPEG-2.5's 8 kHz); else long band 8.
            region1 = g.block_type == 2 ? 3 * sfb.s[3] : sfb.l[8];
            region2 = 576;
        } else {
            region1 = sfb.l[std::min(g.region0_count + 1, 22)];
            region2 = sfb.l[std::min(g.region0_count + g.region1_count + 2, 22)];
        }
        int const big = std::min(g.big_values * 2, 576);
        int i = 0;
        for (; i < big; i += 2) {
            int const book = g.table_select[i < region1 ? 0 : i < region2 ? 1 : 2];
            mp3_data::Codebook const& cb = mp3_data::codebooks[book];
            if (cb.entries == nullptr) {
                is[i] = is[i + 1] = 0;
                continue;
            }
            int const value = huffman_value(bits, t.trees[book]);
            int x = value >> 4, y = value & 15;
            if (cb.linbits && x == 15)
                x += static_cast<int>(bits.read(cb.linbits));
            if (x && bits.bit())
                x = -x;
            if (cb.linbits && y == 15)
                y += static_cast<int>(bits.read(cb.linbits));
            if (y && bits.bit())
                y = -y;
            is[i] = x;
            is[i + 1] = y;
        }
        int const quad_book = g.count1_table ? 33 : 32;
        while (i + 4 <= 576 && bits.position() < end) {
            int const value = huffman_value(bits, t.trees[quad_book]);
            int q[4] = { (value >> 3) & 1, (value >> 2) & 1, (value >> 1) & 1, value & 1 };
            for (int& v : q)
                if (v && bits.bit())
                    v = -v;
            // A quadruple that runs past the granule's bits was never sent.
            if (bits.position() > end)
                break;
            for (int j = 0; j < 4; ++j)
                is[i + j] = q[j];
            i += 4;
        }
        nonzero[ch] = i;
        while (nonzero[ch] > 0 && is[nonzero[ch] - 1] == 0)
            --nonzero[ch];
        bit = end;

        // Requantization (§2.4.3.4): |is|^(4/3) times the global gain, the
        // subblock gain and the scalefactors.
        float const multiplier = g.scalefac_scale ? 1.0f : 0.5f;
        auto line = [&](int index, float exponent) {
            int const v = is[index];
            if (v == 0)
                return;
            float const magnitude = t.pow43[static_cast<std::size_t>(std::min(std::abs(v), 8206))] * std::exp2(exponent);
            xr[static_cast<std::size_t>(ch)][static_cast<std::size_t>(index)] = v < 0 ? -magnitude : magnitude;
        };
        float const global = 0.25f * static_cast<float>(g.global_gain - 210);
        int const limit = nonzero[ch];
        auto long_bands = [&](int from_band, int to_line) {
            for (int b = from_band; b < 22 && sfb.l[b] < to_line; ++b) {
                int const scale = (b < 21 ? sf.l[b] : 0) + (preflag ? pretab[b] : 0);
                float const exponent = global - multiplier * static_cast<float>(scale);
                for (int n = sfb.l[b]; n < std::min(sfb.l[b + 1], to_line); ++n)
                    line(n, exponent);
            }
        };
        if (!short_blocks) {
            long_bands(0, limit);
        } else {
            int first = 0;
            int const boundary = 3 * sfb.s[3];
            if (g.mixed) {
                long_bands(0, std::min(boundary, limit));
                first = 3;
            }
            for (int b = first; b < 13; ++b) {
                int const width = sfb.s[b + 1] - sfb.s[b];
                for (int w = 0; w < 3; ++w) {
                    int const scale = b < 12 ? sf.s[w][b] : 0;
                    float const exponent = global - 2.0f * static_cast<float>(g.subblock_gain[w]) - multiplier * static_cast<float>(scale);
                    int const at = 3 * sfb.s[b] + w * width;
                    for (int n = at; n < at + width && n < limit; ++n)
                        line(n, exponent);
                }
            }
        }
    }

    // Stereo (§2.4.3.4.9): intensity where the right channel's band is
    // coded so, middle/side where the mode says, as they were.
    if (channels == 2 && (intensity || middle_side)) {
        Granule const& g = side.granules[gr][1];
        Scalefactors const& sf = scalefactors[1];
        // Per line: -1 not intensity coded, else the position.
        std::array<int, 576> position;
        position.fill(-1);
        bool const short_blocks = g.window_switching && g.block_type == 2;
        // A band whose position is 7 (MPEG-1) or 16 and above (the lower
        // rates, whose scalefactors run to 31) is not intensity coded. The
        // second is what Chrome and Firefox decode (both through ffmpeg);
        // 13818-3 has the largest value of the band's length instead, which
        // takes out bands of position 1, 3 or 7 that they play as intensity.
        auto legal = [&](int value) {
            return h.lsf() ? value < 16 : value != 7;
        };
        if (intensity) {
            auto const& right = xr[1];
            if (short_blocks) {
                int const lowest = g.mixed ? 3 : 0;
                int highest_start = 0;
                for (int w = 0; w < 3; ++w) {
                    int last = lowest - 1;
                    for (int b = 12; b >= lowest && last < lowest; --b) {
                        int const width = sfb.s[b + 1] - sfb.s[b];
                        int const at = 3 * sfb.s[b] + w * width;
                        for (int n = at; n < at + width; ++n)
                            if (right[static_cast<std::size_t>(n)] != 0.0f) {
                                last = b;
                                break;
                            }
                        if (last >= lowest)
                            break;
                    }
                    int const from = std::max(last + 1, lowest);
                    highest_start = std::max(highest_start, from);
                    int pos11 = -1;
                    for (int b = from; b < 13; ++b) {
                        int value = -1;
                        if (b < 12) {
                            if (legal(sf.s[w][b]))
                                value = sf.s[w][b];
                            if (b == 11)
                                pos11 = value;
                        } else {
                            value = from <= 11 ? pos11 : -1;
                        }
                        int const width = sfb.s[b + 1] - sfb.s[b];
                        int const at = 3 * sfb.s[b] + w * width;
                        for (int n = at; n < at + width; ++n)
                            position[static_cast<std::size_t>(n)] = value;
                    }
                }
                if (g.mixed && highest_start <= 3) {
                    int const boundary = 3 * sfb.s[3];
                    int last = -1;
                    for (int n = boundary - 1; n >= 0; --n)
                        if (right[static_cast<std::size_t>(n)] != 0.0f) {
                            last = n;
                            break;
                        }
                    int b = 0;
                    while (sfb.l[b] <= last)
                        ++b;
                    for (; sfb.l[b] < boundary; ++b) {
                        int const value = legal(sf.l[b]) ? sf.l[b] : -1;
                        for (int n = sfb.l[b]; n < sfb.l[b + 1]; ++n)
                            position[static_cast<std::size_t>(n)] = value;
                    }
                }
            } else {
                int last = -1;
                for (int n = 575; n >= 0; --n)
                    if (right[static_cast<std::size_t>(n)] != 0.0f) {
                        last = n;
                        break;
                    }
                int from = 0;
                while (from < 22 && sfb.l[from] <= last)
                    ++from;
                int pos20 = -1;
                for (int b = from; b < 22; ++b) {
                    int value = -1;
                    if (b < 21) {
                        if (legal(sf.l[b]))
                            value = sf.l[b];
                        if (b == 20)
                            pos20 = value;
                    } else {
                        value = from <= 20 ? pos20 : -1;
                    }
                    for (int n = sfb.l[b]; n < sfb.l[b + 1]; ++n)
                        position[static_cast<std::size_t>(n)] = value;
                }
            }
        }
        float const root_half = static_cast<float>(1.0 / std::numbers::sqrt2);
        float const io = (g.scalefac_compress & 1) ? root_half : static_cast<float>(std::pow(2.0, -0.25));
        int const lines = std::max(nonzero[0], nonzero[1]);
        for (int n = 0; n < 576; ++n) {
            auto const index = static_cast<std::size_t>(n);
            int const p = position[index];
            float const l = xr[0][index];
            float const r = xr[1][index];
            if (p >= 0) {
                float kl = 1, kr = 1;
                if (h.lsf()) {
                    if (p != 0) {
                        if (p & 1)
                            kl = std::pow(io, static_cast<float>((p + 1) / 2));
                        else
                            kr = std::pow(io, static_cast<float>(p / 2));
                    }
                } else {
                    kl = t.is_left[std::min(p, 6)];
                    kr = t.is_right[std::min(p, 6)];
                }
                xr[0][index] = l * kl;
                xr[1][index] = l * kr;
            } else if (middle_side && n < lines) {
                xr[0][index] = (l + r) * root_half;
                xr[1][index] = (l - r) * root_half;
            }
        }
        nonzero[0] = nonzero[1] = 576;
    }

    for (int ch = 0; ch < channels; ++ch) {
        Granule const& g = side.granules[gr][ch];
        auto& x = xr[static_cast<std::size_t>(ch)];
        bool const short_blocks = g.window_switching && g.block_type == 2;
        // Reordering (§2.4.3.4.6): short blocks come band by band and window
        // by window; the IMDCT wants each subband's three windows together.
        if (short_blocks) {
            std::array<float, 576> ordered = x;
            for (int b = g.mixed ? 3 : 0; b < 13; ++b) {
                int const start = sfb.s[b];
                int const width = sfb.s[b + 1] - start;
                for (int w = 0; w < 3; ++w)
                    for (int j = 0; j < width; ++j)
                        ordered[static_cast<std::size_t>(3 * (start + j) + w)] = x[static_cast<std::size_t>(3 * start + w * width + j)];
            }
            x = ordered;
        }
        // Alias reduction (§2.4.3.4.7): long blocks only; in a mixed block,
        // between its two long subbands.
        int const alias_limit = short_blocks ? (g.mixed ? 1 : 0) : 31;
        for (int sb = 1; sb <= alias_limit; ++sb) {
            for (int i = 0; i < 8; ++i) {
                auto const lo = static_cast<std::size_t>(18 * sb - 1 - i);
                auto const hi = static_cast<std::size_t>(18 * sb + i);
                float const a = x[lo], b = x[hi];
                x[lo] = a * t.cs[i] - b * t.ca[i];
                x[hi] = b * t.cs[i] + a * t.ca[i];
            }
        }
        // The IMDCT, windowed, overlapped with the granule before
        // (§2.4.3.4.10), and the odd subbands' odd samples inverted.
        float samples[32][18];
        auto& overlap = m_overlap[static_cast<std::size_t>(ch)];
        for (int sb = 0; sb < 32; ++sb) {
            float const* in = x.data() + 18 * sb;
            float z[36] = {};
            int const type = (g.mixed && sb < 2) ? 0 : (g.window_switching ? g.block_type : 0);
            if (type == 2) {
                for (int w = 0; w < 3; ++w) {
                    for (int i = 0; i < 12; ++i) {
                        float sum = 0;
                        for (int k = 0; k < 6; ++k)
                            sum += in[3 * k + w] * t.imdct_short[k][i];
                        z[6 + 6 * w + i] += sum * t.window_short[i];
                    }
                }
            } else {
                bool any = false;
                for (int k = 0; k < 18 && !any; ++k)
                    any = in[k] != 0.0f;
                if (any) {
                    for (int i = 0; i < 36; ++i) {
                        float sum = 0;
                        for (int k = 0; k < 18; ++k)
                            sum += in[k] * t.imdct_long[k][i];
                        z[i] = sum * t.windows[type][i];
                    }
                }
            }
            for (int i = 0; i < 18; ++i) {
                auto const o = static_cast<std::size_t>(18 * sb + i);
                float v = z[i] + overlap[o];
                overlap[o] = z[18 + i];
                if ((sb & 1) && (i & 1))
                    v = -v;
                samples[sb][i] = v;
            }
        }
        // The polyphase synthesis filterbank (§2.4.3.2.2 and Annex A, Figure
        // A.2): 32 subband samples in, 32 sound samples out.
        auto& v = m_v[static_cast<std::size_t>(ch)];
        int& offset = m_v_offset[ch];
        std::size_t const base = out.size() - static_cast<std::size_t>(h.samples * channels) + static_cast<std::size_t>(gr * 576 * channels + ch);
        for (int s = 0; s < 18; ++s) {
            offset = (offset - 64) & 1023;
            for (int i = 0; i < 64; ++i) {
                float sum = 0;
                for (int k = 0; k < 32; ++k)
                    sum += t.synthesis[i][k] * samples[k][s];
                v[static_cast<std::size_t>((offset + i) & 1023)] = sum;
            }
            for (int j = 0; j < 32; ++j) {
                float sum = 0;
                for (int i = 0; i < 8; ++i) {
                    sum += mp3_data::synthesis_window[j + 64 * i] * v[static_cast<std::size_t>((offset + j + 128 * i) & 1023)];
                    sum += mp3_data::synthesis_window[j + 64 * i + 32] * v[static_cast<std::size_t>((offset + j + 128 * i + 96) & 1023)];
                }
                out[base + static_cast<std::size_t>((s * 32 + j) * channels)] = sum;
            }
        }
    }
}

}
