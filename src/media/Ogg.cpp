#include "media/Ogg.h"

#include "media/Flac.h"
#include "media/Opus.h"

#include <array>
#include <cstring>

namespace sashfold::media {

namespace {

// The page CRC (RFC 3533 §6): 0x04C11DB7, most significant bit first, from
// zero, over the page with its CRC field zeroed.
std::array<std::uint32_t, 256> const& crc_table()
{
    static std::array<std::uint32_t, 256> const table = [] {
        std::array<std::uint32_t, 256> made {};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t crc = i << 24;
            for (int b = 0; b < 8; ++b)
                crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x04C11DB7u : crc << 1;
            made[i] = crc;
        }
        return made;
    }();
    return table;
}

std::uint32_t page_crc(std::span<std::uint8_t const> page)
{
    auto const& table = crc_table();
    std::uint32_t crc = 0;
    for (std::size_t i = 0; i < page.size(); ++i) {
        std::uint8_t const b = (i >= 22 && i < 26) ? 0 : page[i];
        crc = (crc << 8) ^ table[((crc >> 24) ^ b) & 0xFF];
    }
    return crc;
}

std::uint32_t le32(std::uint8_t const* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<std::uint32_t>(p[3]) << 24); }

} // namespace

bool OggParser::sniff(std::span<std::uint8_t const> b)
{
    return b.size() >= 4 && std::memcmp(b.data(), "OggS", 4) == 0;
}

void OggParser::reset()
{
    m_pending.clear();
    m_at = 0;
    m_partial.clear();
    m_page_packets.clear();
}

std::optional<double> OggParser::duration_for_size(std::uint64_t total) const
{
    if (!m_ready || m_bytes_seen <= m_audio_from || m_samples_seen <= 0 || total <= m_audio_from || m_track.sample_rate <= 0)
        return std::nullopt;
    double const seconds_seen = static_cast<double>(m_samples_seen) / m_track.sample_rate;
    return static_cast<double>(total - m_audio_from) * seconds_seen / static_cast<double>(m_bytes_seen - m_audio_from);
}

bool OggParser::append(std::span<std::uint8_t const> bytes)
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

bool OggParser::step()
{
    std::size_t const available = m_pending.size() - m_at;
    std::uint8_t const* const p = m_pending.data() + m_at;
    if (available < 27)
        return false;
    if (std::memcmp(p, "OggS", 4) != 0 || p[4] != 0) {
        ++m_at;
        if (++m_scanned > 256 * 1024 && !m_ready)
            m_failed = true;
        return true;
    }
    std::size_t const segments = p[26];
    if (available < 27 + segments)
        return false;
    std::size_t body = 0;
    for (std::size_t i = 0; i < segments; ++i)
        body += p[27 + i];
    std::size_t const size = 27 + segments + body;
    if (available < size)
        return false;
    std::span<std::uint8_t const> const whole(p, size);
    if (page_crc(whole) != le32(p + 22)) {
        // Not a page (a capture pattern inside another's data): look on.
        ++m_at;
        ++m_scanned;
        return true;
    }
    m_scanned = 0;
    std::uint8_t const flags = p[5];
    std::int64_t granule = 0;
    for (int i = 7; i >= 0; --i)
        granule = (granule << 8) | p[6 + i];
    std::uint32_t const serial = le32(p + 14);
    m_at += size;
    m_bytes_seen += size;
    page(whole, serial, flags, granule);
    return true;
}

void OggParser::page(std::span<std::uint8_t const> whole, std::uint32_t serial, std::uint8_t flags, std::int64_t granule)
{
    bool const continued = flags & 1;
    bool const first = flags & 2;
    bool const last = flags & 4;
    std::size_t const segments = whole[26];
    std::uint8_t const* lacing = whole.data() + 27;
    std::uint8_t const* data = lacing + segments;
    // A stream starting: the one this parser follows if it reads its codec,
    // or the next of a chain after that one ended.
    if (first && (!m_serial || m_ended)) {
        std::size_t const head = segments > 0 ? lacing[0] : 0;
        std::span<std::uint8_t const> const id(data, head);
        Codec codec = Codec::None;
        if (id.size() >= 7 && id[0] == 1 && std::memcmp(id.data() + 1, "vorbis", 6) == 0)
            codec = Codec::Vorbis;
        else if (id.size() >= 19 && std::memcmp(id.data(), "OpusHead", 8) == 0)
            codec = Codec::Opus;
        else if (id.size() >= 13 + 38 && id[0] == 0x7F && std::memcmp(id.data() + 1, "FLAC", 4) == 0)
            codec = Codec::Flac;
        if (codec != Codec::None && (!m_serial || codec == m_codec)) {
            if (m_serial && m_ended) {
                // A chained stream: followed with its own headers, which
                // must be the first's for the decoder to go on with them.
                m_headers.clear();
                m_partial.clear();
                m_ended = false;
            }
            m_serial = serial;
            m_codec = codec;
            m_headers_left = codec == Codec::Vorbis ? 3 : codec == Codec::Opus ? 2 : 1;
        }
    }
    if (!m_serial || serial != *m_serial)
        return;
    // The packets: segments of 255 run on, a shorter one ends a packet.
    std::size_t offset = 0;
    std::vector<std::uint8_t> current = std::move(m_partial);
    m_partial.clear();
    if (continued && current.empty()) {
        // The rest of a packet whose start was not seen: skipped.
        std::size_t i = 0;
        while (i < segments && lacing[i] == 255)
            offset += lacing[i++];
        if (i < segments)
            offset += lacing[i++];
        for (; i < segments; ++i) {
            current.insert(current.end(), data + offset, data + offset + lacing[i]);
            offset += lacing[i];
            if (lacing[i] < 255) {
                packet(std::move(current), false);
                current.clear();
            }
        }
    } else {
        if (!continued)
            current.clear();
        for (std::size_t i = 0; i < segments; ++i) {
            current.insert(current.end(), data + offset, data + offset + lacing[i]);
            offset += lacing[i];
            if (lacing[i] < 255) {
                packet(std::move(current), false);
                current.clear();
            }
        }
    }
    m_partial = std::move(current);
    if (granule != -1)
        flush_page(granule);
    if (last)
        m_ended = true;
}

std::int64_t OggParser::packet_samples(std::span<std::uint8_t const> p)
{
    switch (m_codec) {
    case Codec::Vorbis:
        return m_vorbis.packet_samples(p);
    case Codec::Opus:
        if (std::optional<OpusPacket> const parsed = parse_opus_packet(p))
            return static_cast<std::int64_t>(parsed->frames.size()) * parsed->frame_samples;
        return 0;
    case Codec::Flac: {
        std::optional<FlacStreamInfo> const info = parse_flac_config(m_track.codec_private);
        if (std::optional<FlacFrameHeader> const h = parse_flac_frame_header(p.first(std::min<std::size_t>(p.size(), 16)), info ? &*info : nullptr))
            return h->block_size;
        return 0;
    }
    default:
        return 0;
    }
}

void OggParser::packet(std::vector<std::uint8_t> p, bool)
{
    if (m_headers_left > 0) {
        m_headers.push_back(p);
        --m_headers_left;
        if (m_codec == Codec::Vorbis) {
            if (!m_ready && !m_vorbis.header(p)) {
                m_failed = true;
                return;
            }
        } else if (m_codec == Codec::Flac && m_headers.size() == 1) {
            // The FLAC mapping's first packet: 0x7F "FLAC", its version, how
            // many header packets follow, then "fLaC" and STREAMINFO.
            m_headers_left = (p[7] << 8) | p[8];
            std::vector<std::uint8_t> config(p.begin() + 9, p.end());
            std::optional<FlacStreamInfo> const info = parse_flac_config(config);
            if (!info) {
                m_failed = true;
                return;
            }
            m_flac_rate = info->sample_rate;
            m_track.codec_private = std::move(config);
            m_track.sample_rate = info->sample_rate;
            m_track.channels = static_cast<std::uint32_t>(info->channels);
        }
        if (m_headers_left > 0 || m_ready)
            return;
        // The headers all read: the track.
        m_track.number = 1;
        m_track.kind = WebmTrack::Kind::Audio;
        if (m_codec == Codec::Vorbis) {
            m_track.codec_id = "A_VORBIS";
            m_track.codec_private = join_xiph_laced(m_headers);
            m_track.sample_rate = m_vorbis.sample_rate();
            m_track.channels = static_cast<std::uint32_t>(m_vorbis.channels());
        } else if (m_codec == Codec::Opus) {
            m_track.codec_id = "A_OPUS";
            m_track.codec_private = m_headers[0];
            m_track.sample_rate = 48000;
            m_track.channels = m_headers[0][9];
            m_track.seek_preroll_ns = 80'000'000;
        } else {
            m_track.codec_id = "A_FLAC";
        }
        m_ready = true;
        m_audio_from = m_bytes_seen;
        return;
    }
    if (!m_ready || p.empty())
        return;
    // A FLAC stream that did not count its headers: metadata blocks until
    // the first frame.
    if (m_codec == Codec::Flac && (p[0] != 0xFF || (p.size() > 1 && (p[1] & 0xFE) != 0xF8)))
        return;
    std::int64_t const samples = packet_samples(p);
    m_page_packets.emplace_back(std::move(p), samples);
}

void OggParser::flush_page(std::int64_t granule)
{
    if (m_page_packets.empty() || !m_ready)
        return;
    std::int64_t total = 0;
    for (auto const& [data, samples] : m_page_packets)
        total += samples;
    // The page's packets counted back from its granule, which is where
    // the last of them ends.
    std::int64_t start = granule - total;
    if (!m_base)
        m_base = start;
    int const rate = m_track.sample_rate > 0 ? static_cast<int>(m_track.sample_rate) : 48000;
    std::int64_t t = start - *m_base;
    for (auto& [data, samples] : m_page_packets) {
        WebmFrame frame;
        frame.track = 1;
        frame.time_ns = t * 1'000'000'000ll / rate;
        if (samples > 0)
            frame.duration_ns = static_cast<std::uint64_t>(samples) * 1'000'000'000ull / static_cast<std::uint64_t>(rate);
        frame.key = true;
        frame.data = std::move(data);
        m_frames.push_back(std::move(frame));
        t += samples;
    }
    m_samples_seen = t;
    m_page_packets.clear();
}

}
