#pragma once

// Vorbis I (xiph.org's specification): the sound of .ogg files and of
// older WebM video (Wikimedia's among them). The three headers set the
// decoder up — the identification (rate, channels, the two block sizes),
// the comments (passed over) and the setup: codebooks, floors, residues,
// mappings and modes. Then each audio packet: its mode, a floor per
// channel, the residues by submap, inverse channel coupling, the floor
// curve applied, an inverse MDCT, the window and the overlap with the
// packet before.
//
// Floor type 1 is decoded (every encoder since 2002 writes it); a stream
// using floor type 0 decodes to silence. Checked against ffmpeg's
// decoding of the same files (tests/test_vorbis.cpp).

#include "media/Mdct.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace sashfold::media {

class VorbisDecoder {
public:
    VorbisDecoder();
    ~VorbisDecoder();
    VorbisDecoder(VorbisDecoder&&) noexcept;
    VorbisDecoder& operator=(VorbisDecoder&&) noexcept;

    // The three header packets, in order; false when one is not what it
    // must be.
    bool header(std::span<std::uint8_t const> packet);
    bool ready() const;
    int channels() const;
    int sample_rate() const;
    int short_block() const;
    int long_block() const;

    // How many samples (per channel) a packet yields after the one before
    // it, from its mode alone: what an Ogg page's packets are timed by.
    // The first packet of a stream yields none.
    int packet_samples(std::span<std::uint8_t const> packet);

    struct Result {
        bool ok = false;
        int frames = 0; // samples a channel this packet gave
        int block = 0; // this packet's block size
    };
    // An audio packet: appends its samples, interleaved.
    Result decode(std::span<std::uint8_t const> packet, std::vector<float>& out);
    // Forgets the overlap, as at a seek.
    void reset();

    struct Setup;

private:
    std::unique_ptr<Setup> m_setup;
    int m_previous_block = 0; // 0: no packet yet
    int m_previous_for_count = 0;
    std::vector<std::vector<float>> m_overlap; // each channel's right half, windowed
};

// Vorbis's channel order (§4.3.9, which Opus's family 1 shares) for 3 to 8
// channels: where each of WAVE's order (front left, front right, centre,
// LFE, back left, back right, side left, side right — FLAC's, and what the
// mixing reads) stands in it. `wave_from_vorbis[n][i]` is the Vorbis
// channel holding WAVE channel i; -1 where n channels have none.
extern int const wave_from_vorbis[9][8];
// Puts interleaved samples of `channels` channels from Vorbis's order in
// WAVE's, in place.
void vorbis_to_wave_order(float* samples, int channels, std::size_t frames);

// The three headers as Matroska (and so WebM) keeps them in CodecPrivate:
// Xiph lacing — a count less one, the first two sizes in 255s, then the
// packets.
std::optional<std::vector<std::vector<std::uint8_t>>> split_xiph_laced(std::span<std::uint8_t const> codec_private);
std::vector<std::uint8_t> join_xiph_laced(std::vector<std::vector<std::uint8_t>> const& packets);

}
