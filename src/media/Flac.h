#pragma once

// FLAC, the lossless format (RFC 9639): its own files, and the codec of
// FLAC tracks in Ogg, MP4 and Matroska/WebM. Two pieces:
//
// - FlacParser reads a native FLAC stream as it arrives: the "fLaC" marker
//   and the metadata blocks (STREAMINFO for the stream's shape and length;
//   the rest passed over), then the frames. A frame says not how long it
//   is, so one is taken where the next frame's header begins (its CRC-8
//   right) and its own CRC-16 holds over the bytes between — or, the last,
//   once its CRC-16 holds over all that is left and it reaches the
//   stream's last sample.
// - FlacDecoder decodes a frame: constant, verbatim, fixed-predictor and
//   LPC subframes, Rice-coded residuals, wasted bits, and the three stereo
//   decorrelations; bit for bit what the reference decoder gives.

#include "media/WebM.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace sashfold::media {

struct FlacStreamInfo {
    int min_block = 0;
    int max_block = 0;
    int min_frame = 0;
    int max_frame = 0;
    int sample_rate = 0;
    int channels = 0;
    int bits = 0;
    std::uint64_t total_samples = 0; // 0: not known
};

// The STREAMINFO of a codec configuration as the containers carry it:
// "fLaC" and the metadata blocks (Matroska, Ogg's first packet after its
// own header), MP4's dfLa body (a version and flags, then the blocks), or
// the 34 bytes alone.
std::optional<FlacStreamInfo> parse_flac_config(std::span<std::uint8_t const> config);

// A frame header (RFC 9639 §9.1), its CRC-8 checked; the stream's
// STREAMINFO answers what the header leaves to it.
struct FlacFrameHeader {
    bool variable = false; // the coded number counts samples, not frames
    int block_size = 0;
    int sample_rate = 0;
    int channel_assignment = 0; // 0..7 independent channels, 8 left/side, 9 side/right, 10 mid/side
    int channels = 0;
    int bits = 0;
    std::uint64_t number = 0;
    std::size_t header_bytes = 0;
};
std::optional<FlacFrameHeader> parse_flac_frame_header(std::span<std::uint8_t const> bytes, FlacStreamInfo const* info);

std::uint16_t flac_crc16(std::span<std::uint8_t const> bytes);

class FlacDecoder {
public:
    explicit FlacDecoder(FlacStreamInfo const& info);

    struct Result {
        bool ok = false;
        int channels = 0;
        int sample_rate = 0;
        int frames = 0; // samples a channel
        int bits = 0;
    };
    // One frame, its header and CRC-16 included: the samples, interleaved,
    // as whole numbers of the stream's depth.
    Result decode(std::span<std::uint8_t const> frame, std::vector<std::int32_t>& out);
    // And as floats, full scale at 1.
    Result decode(std::span<std::uint8_t const> frame, std::vector<float>& out);
    // How long the last frame decoded was by its own content: its header,
    // its subframes to the byte, and the CRC-16. 0 when it did not decode.
    std::size_t last_frame_bytes() const { return m_last_bytes; }

private:
    std::size_t m_last_bytes = 0;
    FlacStreamInfo m_info;
    std::vector<std::int32_t> m_scratch;
    std::vector<std::int64_t> m_channels[8];
};

class FlacParser {
public:
    bool append(std::span<std::uint8_t const> bytes);
    bool has_init() const { return m_info.has_value(); }
    WebmTrack const& track() const { return m_track; }
    std::optional<double> duration_seconds() const;
    std::vector<WebmFrame> take_frames() { return std::exchange(m_frames, {}); }
    void reset();
    bool at_boundary() const { return m_at >= m_pending.size(); }
    static bool sniff(std::span<std::uint8_t const> bytes);

private:
    bool step();
    void emit(std::size_t size, FlacFrameHeader const& header);
    std::uint64_t first_sample(FlacFrameHeader const& header) const;

    std::vector<std::uint8_t> m_pending;
    std::size_t m_at = 0;
    bool m_marker = false;
    bool m_metadata_done = false;
    std::size_t m_skip = 0; // of a metadata block still to pass over
    bool m_skip_was_last = false;
    std::optional<FlacStreamInfo> m_info;
    WebmTrack m_track;
    std::vector<WebmFrame> m_frames;
    std::uint64_t m_samples = 0; // played so far, for the next frame's time
    std::size_t m_scanned = 0;
    bool m_failed = false;
    std::optional<FlacDecoder> m_checker; // decodes a last frame to see where it ends
    // The search for where the frame at the read position ends, carried
    // from one append to the next: how far it has looked, and the CRC-16
    // of the frame's bytes up to `m_crc_at`.
    std::size_t m_search = 0;
    std::size_t m_crc_at = 0;
    std::uint16_t m_crc = 0;
    void restart_search() { m_search = m_crc_at = 0; m_crc = 0; }
};

}
