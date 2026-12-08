#pragma once

// A whole sound file decoded at once, for Web Audio's decodeAudioData
// (§1.1.6): any container and codec the engine reads — WAVE, MP3, AAC in
// ADTS or MP4, FLAC, Ogg (Vorbis, Opus, FLAC), WebM (Opus, Vorbis) — the
// first audio track decoded at its own channel count and rate (not mixed
// to the element's stereo), channels planar, surround in WAVE's order, the
// encoder's delay and padding taken off where the file says them (MP3's
// LAME tag, Opus's pre-skip), as browsers give it.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace sashfold::media {

struct DecodedAudio {
    int sample_rate = 0;
    std::vector<std::vector<float>> channels;
};

std::optional<DecodedAudio> decode_audio_file(std::span<std::uint8_t const> bytes, std::string& error);

}
