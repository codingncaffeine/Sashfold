#include "media/VoiceMicrophone.h"

#include <algorithm>
#include <array>
#include <utility>

namespace sashfold::media {

namespace {

constexpr std::size_t block = VoiceProcessor::block;
constexpr std::uint64_t ring_frames = 48000;
// How far ahead of what is heard, what is played is laid: either may come in
// late, and an echo that seemed to come before its sound could not be found.
constexpr std::uint64_t ahead = block;

}

VoiceMicrophone::VoiceMicrophone(std::shared_ptr<platform::Microphone> from, VoiceOptions options)
    : m_from(std::move(from))
    , m_played(m_from->played())
    , m_channels(std::max(1u, m_from->channels()))
    , m_options(options)
    , m_at(m_from->recorded())
    , m_beside(block)
    , m_ring(static_cast<std::size_t>(ring_frames) * m_channels)
{
}

void VoiceMicrophone::set_options(VoiceOptions options)
{
    std::lock_guard<std::mutex> const guard(m_mutex);
    if (m_options == options)
        return;
    m_options = options;
    m_processor.reset();
}

std::uint64_t VoiceMicrophone::recorded() const
{
    std::lock_guard<std::mutex> const guard(m_mutex);
    take();
    return m_recorded;
}

std::size_t VoiceMicrophone::read(std::uint64_t& at, std::span<float> interleaved)
{
    std::lock_guard<std::mutex> const guard(m_mutex);
    take();
    at = std::clamp(at, m_recorded > ring_frames ? m_recorded - ring_frames : 0, m_recorded);
    std::size_t const frames = static_cast<std::size_t>(std::min<std::uint64_t>(m_recorded - at, interleaved.size() / m_channels));
    for (std::size_t i = 0; i < frames; ++i, ++at) {
        for (unsigned c = 0; c < m_channels; ++c)
            interleaved[i * m_channels + c] = m_ring[static_cast<std::size_t>(at % ring_frames) * m_channels + c];
    }
    return frames;
}

void VoiceMicrophone::take() const
{
    for (;;) {
        std::uint64_t const there = m_from->recorded();
        if (there < m_at + held + block)
            return;
        m_taken.resize(block * m_channels);
        std::uint64_t const from = m_at;
        if (m_from->read(m_at, m_taken) != block)
            return;
        if (m_at != from + block)
            m_dry = true; // it was not listened to for so long that some is gone
        std::array<float, block> samples {};
        if (m_options.any()) {
            if (!m_processor)
                m_processor.emplace(m_options);
            for (std::size_t i = 0; i < block; ++i) {
                for (unsigned c = 0; c < m_channels; ++c)
                    samples[i] += m_taken[i * m_channels + c] / static_cast<float>(m_channels);
            }
            if (m_options.echo)
                take_played(there - m_at + block);
            std::array<float, block> out {};
            m_processor->process(samples, m_beside, out);
            for (std::size_t i = 0; i < block; ++i)
                std::fill_n(m_taken.begin() + static_cast<std::ptrdiff_t>(i * m_channels), m_channels, out[i]);
        }
        for (std::size_t i = 0; i < block; ++i, ++m_recorded) {
            for (unsigned c = 0; c < m_channels; ++c)
                m_ring[static_cast<std::size_t>(m_recorded % ring_frames) * m_channels + c] = m_taken[i * m_channels + c];
        }
    }
}

// What was played while the block was heard whose first sample is `waiting`
// samples old. The two are recorded each by its own clock, and a loudspeaker
// that rests is not recorded at all: they are laid beside each other by how
// long ago each was, and then taken on from there for as long as they keep
// step.
void VoiceMicrophone::take_played(std::uint64_t waiting) const
{
    waiting -= ahead; // (never less than what is held)
    std::fill(m_beside.begin(), m_beside.end(), 0.0F);
    if (!m_played || !m_played->ok())
        return;
    std::uint64_t const there = m_played->recorded();
    std::uint64_t behind = there - std::min(there, m_played_at);
    if (behind > waiting + held)
        m_dry = true; // fallen out of step
    std::size_t silent = 0;
    if (m_dry) {
        if (behind > waiting) {
            m_played_at = there - waiting;
            behind = waiting;
        }
        silent = static_cast<std::size_t>(std::min<std::uint64_t>(waiting - behind, block));
        if (silent == block)
            return;
    }
    unsigned const channels = std::max(1u, m_played->channels());
    m_taken_played.resize((block - silent) * channels);
    std::size_t const got = m_played->read(m_played_at, m_taken_played);
    for (std::size_t i = 0; i < got; ++i) {
        for (unsigned c = 0; c < channels; ++c)
            m_beside[silent + i] += m_taken_played[i * channels + c] / static_cast<float>(channels);
    }
    m_dry = got < block - silent;
}

}
