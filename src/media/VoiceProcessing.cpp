#include "media/VoiceProcessing.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <utility>

namespace sashfold::media {

namespace {

constexpr std::size_t block = VoiceProcessor::block;
constexpr std::size_t whole = block * 2; // the transform's length
constexpr std::size_t bins = block + 1;
constexpr std::size_t partitions = 28; // about 300 ms of echo, the way to the loudspeaker included

// How much of the echo's way through the room is the same a block later, and
// how slowly what is not echo is taken to change.
constexpr float stays = 0.999F;
constexpr float other_kept = 0.95F;
constexpr float doubt_at_first = 1;

using Complex = std::complex<float>;

struct Tables {
    std::array<Complex, whole / 2> turns;
    std::array<std::size_t, whole> places {};
    std::array<float, whole> window {}; // whose square, laid half over the next, adds up to one
    Tables()
    {
        for (std::size_t i = 0; i < whole / 2; ++i)
            turns[i] = std::polar(1.0F, static_cast<float>(-2 * std::numbers::pi * static_cast<double>(i) / whole));
        for (std::size_t i = 1; i < whole; ++i)
            places[i] = places[i / 2] / 2 + (i % 2 != 0 ? whole / 2 : 0);
        for (std::size_t i = 0; i < whole; ++i)
            window[i] = static_cast<float>(std::sin(std::numbers::pi * (static_cast<double>(i) + 0.5) / whole));
    }
};

Tables const& tables()
{
    static Tables const made;
    return made;
}

void transform(std::array<Complex, whole>& values, bool back)
{
    Tables const& t = tables();
    for (std::size_t i = 0; i < whole; ++i) {
        if (i < t.places[i])
            std::swap(values[i], values[t.places[i]]);
    }
    for (std::size_t half = 1; half < whole; half *= 2) {
        std::size_t const step = whole / 2 / half;
        for (std::size_t from = 0; from < whole; from += half * 2) {
            for (std::size_t i = 0; i < half; ++i) {
                Complex const turn = back ? std::conj(t.turns[i * step]) : t.turns[i * step];
                Complex const a = values[from + i];
                Complex const b { values[from + i + half].real() * turn.real() - values[from + i + half].imag() * turn.imag(),
                    values[from + i + half].real() * turn.imag() + values[from + i + half].imag() * turn.real() };
                values[from + i] = a + b;
                values[from + i + half] = a - b;
            }
        }
    }
}

void to_spectrum(std::span<float const> samples, std::vector<Complex>& out)
{
    std::array<Complex, whole> values;
    for (std::size_t i = 0; i < whole; ++i)
        values[i] = samples[i];
    transform(values, false);
    out.assign(values.begin(), values.begin() + bins);
}

void to_samples(std::vector<Complex> const& spectrum, std::span<float> out)
{
    std::array<Complex, whole> values;
    std::copy(spectrum.begin(), spectrum.end(), values.begin());
    for (std::size_t i = bins; i < whole; ++i)
        values[i] = std::conj(spectrum[whole - i]);
    transform(values, true);
    for (std::size_t i = 0; i < whole; ++i)
        out[i] = values[i].real() / static_cast<float>(whole);
}

// Takes the second half of the samples off two spectra of real sound, both
// in one transform: one as its real part, the other as its imaginary part.
void keep_first_halves(std::vector<Complex>& one, std::vector<Complex>& two)
{
    std::array<Complex, whole> values;
    for (std::size_t k = 0; k < bins; ++k)
        values[k] = { one[k].real() - two[k].imag(), one[k].imag() + two[k].real() };
    for (std::size_t k = bins; k < whole; ++k) {
        std::size_t const m = whole - k;
        values[k] = { one[m].real() + two[m].imag(), two[m].real() - one[m].imag() };
    }
    transform(values, true);
    for (std::size_t i = 0; i < block; ++i)
        values[i] /= static_cast<float>(whole);
    std::fill(values.begin() + block, values.end(), Complex());
    transform(values, false);
    for (std::size_t k = 0; k < bins; ++k) {
        Complex const a = values[k];
        Complex const b = std::conj(values[(whole - k) % whole]);
        one[k] = (a + b) * 0.5F;
        Complex const difference = (a - b) * 0.5F;
        two[k] = { difference.imag(), -difference.real() };
    }
}

float power_of(std::span<float const> samples)
{
    float sum = 0;
    for (float const one : samples)
        sum += one * one;
    return sum;
}

}

VoiceProcessor::VoiceProcessor(VoiceOptions options)
    : m_options(options)
    , m_played(partitions, Spectrum(bins))
    , m_weights(partitions, Spectrum(bins))
    , m_last_played(block)
    , m_doubt(partitions, std::vector<float>(bins, doubt_at_first))
    , m_other(bins)
    , m_echo_left(bins)
    , m_residual(bins)
    , m_before(block)
    , m_before_echo(block)
    , m_last_echo(block)
    , m_tail(block)
    , m_noise(bins)
    , m_smooth(bins)
    , m_lowest(bins, 1e9F)
    , m_lowest_now(bins, 1e9F)
    , m_clean_power(bins)
{
}

void VoiceProcessor::process(std::span<float const, block> heard, std::span<float const> played, std::span<float, block> out)
{
    std::vector<float> left(heard.begin(), heard.end());
    if (m_options.echo)
        cancel(heard, played, left);
    if (m_options.echo || m_options.noise)
        clean(left, out);
    else
        std::copy_n(std::exchange(m_before, left).begin(), block, out.begin());
    if (m_options.gain)
        level(out);
    for (float& sample : out)
        sample = std::clamp(sample, -1.0F, 1.0F);
}

void VoiceProcessor::cancel(std::span<float const, block> heard, std::span<float const> played, std::vector<float>& left)
{
    // The newest block played, with the one before it.
    std::vector<float> two(m_last_played);
    two.resize(whole);
    if (played.size() == block)
        std::copy(played.begin(), played.end(), two.begin() + block);
    std::copy(two.begin() + block, two.end(), m_last_played.begin());
    m_newest = (m_newest + partitions - 1) % partitions;
    to_spectrum(two, m_played[m_newest]);

    // The echo as the filter has it, and what is left without it.
    Spectrum echo(bins);
    for (std::size_t p = 0; p < partitions; ++p) {
        Spectrum const& sound = m_played[(m_newest + p) % partitions];
        Spectrum const& weight = m_weights[p];
        for (std::size_t k = 0; k < bins; ++k)
            echo[k] += Complex(sound[k].real() * weight[k].real() - sound[k].imag() * weight[k].imag(),
                sound[k].real() * weight[k].imag() + sound[k].imag() * weight[k].real());
    }
    std::vector<float> samples(whole);
    to_samples(echo, samples);
    std::span<float const> const echoed(samples.data() + block, block);
    for (std::size_t i = 0; i < block; ++i)
        left[i] = heard[i] - echoed[i];

    float const heard_power = power_of(heard);
    float const left_power = power_of(left);
    // A filter that for a while adds more than it takes has lost its way:
    // from the start.
    m_heard_mean += 0.04F * (heard_power - m_heard_mean);
    m_left_mean += 0.04F * (left_power - m_left_mean);
    if (!(m_left_mean <= m_heard_mean * 1.5F + 1e-3F)) {
        m_left_mean = m_heard_mean;
        for (Spectrum& weight : m_weights)
            std::fill(weight.begin(), weight.end(), Complex());
        for (std::vector<float>& doubt : m_doubt)
            std::fill(doubt.begin(), doubt.end(), doubt_at_first);
        std::copy(heard.begin(), heard.end(), left.begin());
        std::fill(m_last_echo.begin(), m_last_echo.end(), 0.0F);
        return;
    }
    m_last_echo.assign(echoed.begin(), echoed.end());

    std::vector<float> padded(whole);
    std::copy(left.begin(), left.end(), padded.begin() + block);
    Spectrum error;
    to_spectrum(padded, error);

    // How far each weight is moved is how unsure of it the filter is,
    // against everything in what is left that is not echo.
    std::vector<float> unsure(bins);
    for (std::size_t p = 0; p < partitions; ++p) {
        Spectrum const& sound = m_played[(m_newest + p) % partitions];
        for (std::size_t k = 0; k < bins; ++k)
            unsure[k] += 0.5F * m_doubt[p][k] * std::norm(sound[k]);
    }
    for (std::size_t k = 0; k < bins; ++k) {
        m_other[k] = other_kept * m_other[k] + (1 - other_kept) * std::norm(error[k]);
        m_echo_left[k] = unsure[k];
        unsure[k] = 1 / (unsure[k] + m_other[k] + 1e-6F);
    }
    std::array<Spectrum, 2> changes { Spectrum(bins), Spectrum(bins) };
    static_assert(partitions % 2 == 0);
    for (std::size_t p = 0; p < partitions; ++p) {
        Spectrum const& sound = m_played[(m_newest + p) % partitions];
        std::vector<float>& doubt = m_doubt[p];
        Spectrum& change = changes[p % 2];
        for (std::size_t k = 0; k < bins; ++k) {
            float const step = doubt[k] * unsure[k];
            change[k] = { step * (sound[k].real() * error[k].real() + sound[k].imag() * error[k].imag()),
                step * (sound[k].real() * error[k].imag() - sound[k].imag() * error[k].real()) };
            doubt[k] *= 1 - 0.5F * step * std::norm(sound[k]);
        }
        if (p % 2 == 0)
            continue;
        // A part of the filter is a block long: what wrapped round is taken off.
        keep_first_halves(changes[0], changes[1]);
        for (std::size_t const q : { p - 1, p }) {
            for (std::size_t k = 0; k < bins; ++k) {
                m_weights[q][k] += changes[q % 2][k];
                // The room changes, a little all the time.
                m_doubt[q][k] = stays * stays * m_doubt[q][k] + (1 - stays * stays) * std::norm(m_weights[q][k]) + 1e-9F;
            }
        }
    }
}

void VoiceProcessor::clean(std::vector<float> const& left, std::span<float, block> out)
{
    Tables const& t = tables();
    std::vector<float> samples(m_before);
    samples.insert(samples.end(), left.begin(), left.end());
    m_before = left;
    for (std::size_t i = 0; i < whole; ++i)
        samples[i] *= t.window[i];
    Spectrum spectrum;
    to_spectrum(samples, spectrum);

    if (m_options.echo) {
        // What may still be there: as much as the filter is unsure of, never
        // less than a trace of what it took out, dying away slowly.
        std::vector<float> echo(m_before_echo);
        echo.insert(echo.end(), m_last_echo.begin(), m_last_echo.end());
        m_before_echo = m_last_echo;
        for (std::size_t i = 0; i < whole; ++i)
            echo[i] *= t.window[i];
        Spectrum echoed;
        to_spectrum(echo, echoed);
        for (std::size_t k = 0; k < bins; ++k)
            m_residual[k] = std::max(0.6F * m_residual[k], std::max(0.003F * std::norm(echoed[k]), m_echo_left[k]));
    }

    ++m_blocks;
    for (std::size_t k = 0; k < bins; ++k) {
        float const power = std::norm(spectrum[k]);
        if (m_options.noise) {
            // The noise is what is there when nothing else is: the lowest
            // the power has been within the last two seconds or so.
            m_smooth[k] = m_blocks == 1 ? power : 0.85F * m_smooth[k] + 0.15F * power;
            m_lowest[k] = std::min(m_lowest[k], m_smooth[k]);
            m_lowest_now[k] = std::min(m_lowest_now[k], m_smooth[k]);
            m_noise[k] = 2.0F * m_lowest[k]; // (a minimum lies below the mean)
        }
        float const unwanted = m_noise[k] + m_residual[k] + 1e-12F;
        // The gain that errs least, given how far the wanted stands above
        // the rest: mostly as it stood a block ago, which keeps what is
        // left of the noise from twittering.
        float const above = std::max(0.0F, power / unwanted - 1);
        float const wanted = 0.94F * m_clean_power[k] / unwanted + 0.06F * above;
        float const quietest = m_residual[k] > m_noise[k] ? 0.01F : 0.12F;
        float const gain = std::max(quietest, wanted / (1 + wanted));
        spectrum[k] *= gain;
        m_clean_power[k] = gain * gain * power;
    }
    if (m_blocks % 100 == 0) {
        m_lowest = m_lowest_now;
        std::fill(m_lowest_now.begin(), m_lowest_now.end(), 1e9F);
    }
    to_samples(spectrum, samples);
    for (std::size_t i = 0; i < block; ++i) {
        out[i] = m_tail[i] + samples[i] * t.window[i];
        m_tail[i] = samples[block + i] * t.window[block + i];
    }
}

void VoiceProcessor::level(std::span<float, block> samples)
{
    constexpr float target = 0.1F; // -20 dB below the most there is
    float const now = std::sqrt(power_of(samples) / static_cast<float>(block));
    // The level of the room follows down at once and up slowly; only what
    // stands clear of it is a voice, by which the gain is set.
    m_floor = now < m_floor ? 0.9F * m_floor + 0.1F * now : std::min(m_floor * 1.005F + 1e-7F, now);
    float const before = m_gain;
    if (now > 0.003F && now > m_floor * 4) {
        float const wanted = std::clamp(target / now, 0.25F, 8.0F);
        m_gain *= std::pow(wanted / m_gain, wanted < m_gain ? 0.05F : 0.01F);
    }
    // Never so much that a peak is cut off.
    float peak = 0;
    for (float const sample : samples)
        peak = std::max(peak, std::fabs(sample));
    if (peak * m_gain > 0.95F)
        m_gain = 0.95F / peak;
    for (std::size_t i = 0; i < block; ++i)
        samples[i] *= before + (m_gain - before) * static_cast<float>(i + 1) / static_cast<float>(block);
}

}
