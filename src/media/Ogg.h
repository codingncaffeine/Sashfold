#pragma once

// Ogg (RFC 3533), the container of .ogg, .oga and .opus files and of
// internet radio: pages, each checked by its CRC, carrying the packets of
// one or more logical streams. The first stream whose first packet is a
// codec read here — Vorbis, Opus or FLAC (the Ogg mappings of each) — is
// the track; its header packets become the track's configuration in the
// form Matroska keeps it (Vorbis's three Xiph-laced, Opus's OpusHead,
// FLAC's "fLaC" and STREAMINFO), so one decoder serves every container.
// Packets are timed from the pages' granule positions, each page's
// packets counted back from its end by their own lengths, and the first
// put at zero (a radio stream joined midway starts at its beginning).
// A chained stream — a new one after the last ends, as radio sends at a
// change of song — is followed when it is of the same codec.

#include "media/Vorbis.h"
#include "media/WebM.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace sashfold::media {

class OggParser {
public:
    bool append(std::span<std::uint8_t const> bytes);
    bool has_init() const { return m_ready; }
    WebmTrack const& track() const { return m_track; }
    std::optional<double> duration_seconds() const { return std::nullopt; }
    // The length a file of this size implies, from what has been read.
    std::optional<double> duration_for_size(std::uint64_t total_bytes) const;
    std::vector<WebmFrame> take_frames() { return std::exchange(m_frames, {}); }
    void reset();
    bool at_boundary() const { return m_at >= m_pending.size(); }
    static bool sniff(std::span<std::uint8_t const> bytes);

private:
    enum class Codec { None,
        Vorbis,
        Opus,
        Flac };
    bool step();
    void page(std::span<std::uint8_t const> page, std::uint32_t serial, std::uint8_t flags, std::int64_t granule);
    void packet(std::vector<std::uint8_t> packet, bool first_of_stream);
    std::int64_t packet_samples(std::span<std::uint8_t const> packet);
    void flush_page(std::int64_t granule);

    std::vector<std::uint8_t> m_pending;
    std::size_t m_at = 0;
    std::size_t m_scanned = 0;
    bool m_failed = false;

    Codec m_codec = Codec::None;
    std::optional<std::uint32_t> m_serial;
    bool m_ended = false; // the stream's last page came
    int m_headers_left = 0;
    std::vector<std::vector<std::uint8_t>> m_headers;
    VorbisDecoder m_vorbis; // for the packets' lengths
    int m_flac_rate = 0;
    bool m_ready = false;
    WebmTrack m_track;
    std::vector<std::uint8_t> m_partial; // a packet continued on the next page
    // The audio packets completed on the page being read, with their lengths.
    std::vector<std::pair<std::vector<std::uint8_t>, std::int64_t>> m_page_packets;
    std::optional<std::int64_t> m_base; // the first packet's granule start
    std::vector<WebmFrame> m_frames;
    std::uint64_t m_bytes_seen = 0; // of every page read
    std::int64_t m_samples_seen = 0;
    std::uint64_t m_audio_from = 0; // the bytes of the pages before the sound
};

}
