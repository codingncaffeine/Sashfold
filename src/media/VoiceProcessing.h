#pragma once

// What makes a microphone fit for a conversation (Media Capture §4.3.8's
// echoCancellation, noiseSuppression and autoGainControl): what the
// loudspeakers play is taken out of what it hears, steady noise is brought
// down, and a voice is brought to an even level.
//
// The echo is found by an adaptive filter over the sound that is played, a
// block of the spectrum at a time (the multidelay block filter of Soo and
// Pang), each weight of which is followed by a Kalman filter (Enzner and
// Vary's, in the parts of Kuech, Mabande and Enzner): it moves by how unsure
// of it the filter is, against all that is heard and is not echo, and so
// learns while only the other end speaks and holds still while the reader
// does. What that leaves, and the noise, are brought down together by a gain
// for each part of the spectrum.

#include <complex>
#include <cstddef>
#include <span>
#include <vector>

namespace sashfold::media {

struct VoiceOptions {
    bool echo = false;
    bool noise = false;
    bool gain = false;
    bool any() const { return echo || noise || gain; }
    friend bool operator==(VoiceOptions const&, VoiceOptions const&) = default;
};

// One channel at 48 kHz.
class VoiceProcessor {
public:
    static constexpr std::size_t block = 512; // samples in and out at a time, a little over 10 ms
    // How much later than it came in a sample goes out.
    static constexpr std::size_t delay = block;

    explicit VoiceProcessor(VoiceOptions options);
    // A block of what the microphone heard, and what was being played as it
    // did, or nothing when nothing was.
    void process(std::span<float const, block> heard, std::span<float const> played, std::span<float, block> out);

private:
    using Spectrum = std::vector<std::complex<float>>;
    void cancel(std::span<float const, block> heard, std::span<float const> played, std::vector<float>& left);
    void clean(std::vector<float> const& left, std::span<float, block> out);
    void level(std::span<float, block> samples);

    VoiceOptions m_options;

    // The echo's filter: the spectra of the last blocks played, the newest
    // at m_newest, and a weight for each.
    std::vector<Spectrum> m_played;
    std::vector<Spectrum> m_weights;
    std::size_t m_newest = 0;
    std::vector<float> m_last_played; // the block before
    float m_heard_mean = 0;
    float m_left_mean = 0;
    std::vector<std::vector<float>> m_doubt; // how unsure of each weight it is: the variance of its error
    std::vector<float> m_other; // the power of what is not echo
    std::vector<float> m_echo_left; // the power of the echo that being unsure may leave
    std::vector<float> m_residual; // the power of the echo thought to be left

    std::vector<float> m_before; // the last block of what was left
    std::vector<float> m_before_echo;
    std::vector<float> m_last_echo;
    std::vector<float> m_tail; // the half of the last window still to be added to
    std::vector<float> m_noise;
    std::vector<float> m_smooth;
    std::vector<float> m_lowest;
    std::vector<float> m_lowest_now;
    std::vector<float> m_clean_power;
    std::size_t m_blocks = 0;

    float m_gain = 1;
    float m_floor = 1e-4F;
};

}
