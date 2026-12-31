#pragma once

// A microphone heard through a VoiceProcessor: one for each track, for each
// has a say of its own over its echo, its noise and its level.

#include "media/VoiceProcessing.h"
#include "platform/Capture.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace sashfold::media {

class VoiceMicrophone final : public platform::Microphone {
public:
    // How long a sample is held back until what was played with it is sure
    // to be there too.
    static constexpr std::size_t held = VoiceProcessor::block * 3;
    // What going through here adds to the sound's way, in seconds.
    static constexpr double latency = static_cast<double>(held + VoiceProcessor::block + VoiceProcessor::delay) / 48000;

    // `from` records at 48 kHz.
    VoiceMicrophone(std::shared_ptr<platform::Microphone> from, VoiceOptions options);

    void set_options(VoiceOptions options);
    std::shared_ptr<platform::Microphone> const& from() const { return m_from; }

    unsigned rate() const override { return m_from->rate(); }
    unsigned channels() const override { return m_channels; }
    std::uint64_t recorded() const override;
    std::size_t read(std::uint64_t& at, std::span<float> interleaved) override;
    bool ok() const override { return m_from->ok(); }

private:
    void take() const;
    void take_played(std::uint64_t waiting) const;

    std::shared_ptr<platform::Microphone> m_from;
    std::shared_ptr<platform::Microphone> m_played;
    unsigned m_channels;

    // Whoever listens has what was recorded since taken through.
    mutable std::mutex m_mutex;
    mutable VoiceOptions m_options;
    mutable std::optional<VoiceProcessor> m_processor;
    mutable std::uint64_t m_at = 0;
    mutable std::uint64_t m_played_at = 0;
    mutable bool m_dry = true; // nothing was being played
    mutable std::vector<float> m_taken;
    mutable std::vector<float> m_taken_played;
    mutable std::vector<float> m_beside; // what was played, a block of it
    mutable std::vector<float> m_ring; // the last second
    mutable std::uint64_t m_recorded = 0;
};

}
