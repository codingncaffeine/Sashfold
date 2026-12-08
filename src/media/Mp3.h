#pragma once

// MPEG-1 and MPEG-2 Audio Layer III, the MP3 of every podcast and sound
// effect: ISO/IEC 11172-3 §2.4 with the lower sampling rates of ISO/IEC
// 13818-3 and the 8 to 12 kHz ones of MPEG-2.5 beside it, as Chrome and
// Firefox play them. Two pieces:
//
// - MpegAudioParser cuts a byte stream (a file as it arrives) into frames:
//   ID3v2 tags passed over, a frame taken only once the next one is seen to
//   follow it (until the stream is locked on), and the encoder's
//   Xing/Info/VBRI frame read for the frame count and not played. It reads
//   AAC's ADTS streams the same way (ISO/IEC 13818-7 §6.2, an .aac file or
//   an internet radio's stream), handing the AAC decoder each raw block
//   with the AudioSpecificConfig the first header implies.
// - Mp3Decoder turns a frame into samples: side information, the bit
//   reservoir, scalefactors, Huffman-coded lines, requantization, middle/
//   side and intensity stereo, reordering, alias reduction, the IMDCT with
//   its four windows and the polyphase synthesis filterbank.
//
// Checked line for line against ffmpeg's decoding of the same files
// (tests/test_mp3.cpp, tools/mp3-make-tests.sh).

#include "media/WebM.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace sashfold::media {

struct MpegAudioHeader {
    int version = 1; // 1: MPEG-1; 2: MPEG-2 (the lower rates); 3: MPEG-2.5
    int layer = 3;
    bool crc = false;
    int bitrate = 0; // bits a second
    int sample_rate = 0;
    bool padding = false;
    int mode = 0; // 0 stereo, 1 joint stereo, 2 dual channel, 3 single channel
    int mode_extension = 0;
    int frame_bytes = 0; // the header included
    int samples = 0; // a channel's samples in the frame: 1152 (MPEG-1) or 576
    int channels() const { return mode == 3 ? 1 : 2; }
    bool lsf() const { return version != 1; }
};

// The four bytes of a Layer III frame header; nothing for another layer,
// a reserved field or the free format.
std::optional<MpegAudioHeader> parse_mpeg_audio_header(std::span<std::uint8_t const>);

// An ADTS frame header (ISO/IEC 13818-7 §6.2.1): AAC's own framing, seven
// bytes and two more for a CRC; nothing for a reserved rate or layout, or
// a header that is not one.
struct AdtsHeader {
    int object_type = 2; // the profile plus one: 1 Main, 2 LC, 3 SSR, 4 LTP
    int sample_rate_index = 0;
    int sample_rate = 0;
    int channel_configuration = 0;
    int frame_bytes = 0; // the header included
    int header_bytes = 7;
    int blocks = 1; // raw data blocks in the frame
};
std::optional<AdtsHeader> parse_adts_header(std::span<std::uint8_t const>);

// What an encoder writes in the frame before the sound: LAME's Xing or
// Info frame, or Fraunhofer's VBRI.
struct MpegAudioInfo {
    std::optional<std::uint32_t> frames;
    std::optional<std::uint32_t> bytes;
    int encoder_delay = 0; // LAME's tag: samples the encoder put before the sound
    int encoder_padding = 0; // and after it
};
std::optional<MpegAudioInfo> read_mpeg_audio_info(std::span<std::uint8_t const> frame, MpegAudioHeader const&);

class MpegAudioParser {
public:
    // False once the bytes are found not to be MPEG audio at all.
    bool append(std::span<std::uint8_t const>);
    bool has_init() const { return m_locked; }
    WebmTrack const& track() const { return m_track; }
    std::optional<double> duration_seconds() const;
    // A constant bit rate stream's length from the size of the whole file,
    // as browsers estimate it before the end has come.
    std::optional<double> duration_for_size(std::uint64_t total_bytes) const;
    std::vector<WebmFrame> take_frames() { return std::exchange(m_frames, {}); }
    std::optional<MpegAudioInfo> const& info() const { return m_info; }
    // abort(): what is half read is forgotten, and the next frame is looked for again.
    void reset();
    bool at_boundary() const { return m_pending.size() == m_at; }

    // Bytes that begin as MPEG audio does: an ID3v2 tag, a Layer III header
    // or an ADTS one.
    static bool sniff(std::span<std::uint8_t const>);

private:
    bool step();
    bool step_adts(AdtsHeader const& header);

    std::vector<std::uint8_t> m_pending;
    std::size_t m_at = 0;
    std::uint64_t m_consumed = 0; // bytes of the stream before m_pending[0]
    std::uint64_t m_skip = 0; // of a tag still to pass over
    bool m_locked = false;
    bool m_first = true;
    MpegAudioHeader m_header; // of the first frame: what the stream is
    bool m_adts = false; // ...or an ADTS stream, with its first header
    AdtsHeader m_adts_header;
    std::uint64_t m_frame_bytes_seen = 0; // of the frames taken, for a length from the file's size
    std::uint64_t m_first_offset = 0;
    std::uint64_t m_frame_count = 0;
    std::optional<MpegAudioInfo> m_info;
    WebmTrack m_track;
    std::vector<WebmFrame> m_frames;
    std::size_t m_scanned = 0; // bytes searched without a frame, to give up on what is not MPEG audio
};

class Mp3Decoder {
public:
    Mp3Decoder();

    struct Result {
        bool ok = false; // decoded; false: silence stands in for it (a reservoir not yet filled, a broken frame)
        int channels = 0;
        int sample_rate = 0;
        int frames = 0; // samples a channel
    };
    // One frame, its header included; appends the samples interleaved.
    Result decode(std::span<std::uint8_t const> frame, std::vector<float>& out);
    void reset();

private:
    struct Granule {
        int part2_3_length = 0;
        int big_values = 0;
        int global_gain = 0;
        int scalefac_compress = 0;
        bool window_switching = false;
        int block_type = 0;
        bool mixed = false;
        int table_select[3] = {};
        int subblock_gain[3] = {};
        int region0_count = 0;
        int region1_count = 0;
        bool preflag = false;
        bool scalefac_scale = false;
        bool count1_table = false;
    };
    struct SideInfo {
        int main_data_begin = 0;
        bool scfsi[2][4] = {};
        Granule granules[2][2];
    };
    struct Scalefactors {
        int l[22] = {};
        int s[3][13] = {};
    };

    void decode_granule(MpegAudioHeader const&, SideInfo const&, int gr, std::vector<std::uint8_t> const& main, std::size_t& bit, std::vector<float>& out);

    std::vector<std::uint8_t> m_reservoir;
    Scalefactors m_scalefactors[2]; // granule 0's, which granule 1 may share (scfsi)
    std::array<std::array<float, 576>, 2> m_overlap {};
    std::array<std::array<float, 1024>, 2> m_v {};
    int m_v_offset[2] = {};
    int m_rate = 0;
};

}
