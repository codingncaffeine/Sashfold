#include "media/AudioDecoder.h"

#include "media/Aac.h"
#include "media/Flac.h"
#include "media/Vorbis.h"
#include "media/Mp3.h"
#include "media/Opus.h"
#include "media/Resampler.h"

#include <cmath>
#include <optional>

namespace sashfold::media {

namespace {

class OpusAudioDecoder final : public AudioDecoder {
public:
    OpusAudioDecoder()
        : m_opus(output_channels)
    {
    }
    int native_rate() const override { return 48000; }
    Result decode(std::span<std::uint8_t const> packet, std::vector<float>& out) override
    {
        OpusDecoder::Result const r = m_opus.decode(packet, out);
        Result result;
        if (r.outcome == OpusDecoder::Outcome::Invalid) {
            m_opus.conceal(960, out);
            result.input_frames = 960;
            return result;
        }
        result.ok = r.outcome == OpusDecoder::Outcome::Decoded;
        result.input_frames = static_cast<std::size_t>(r.samples);
        return result;
    }
    void reset() override { m_opus.reset(); }

private:
    OpusDecoder m_opus;
};

// AAC: its channels mixed down to two (ITU-R BS.775's weights, the center
// and surrounds at -3 dB), then brought to the speakers' rate.
class AacAudioDecoder final : public AudioDecoder {
public:
    explicit AacAudioDecoder(AacConfig const& config)
        : m_decoder(config)
        , m_config(config)
        , m_resampler(output_channels, m_decoder.output_rate(), output_rate)
        , m_resampler_rate(m_decoder.output_rate())
    {
    }
    // Timed by the core's frames: a block is 1024 of them whether or not
    // spectral band replication doubles what comes out.
    int native_rate() const override { return m_config.sample_rate; }
    Result decode(std::span<std::uint8_t const> packet, std::vector<float>& out) override
    {
        Result result;
        result.input_frames = 1024;
        m_frame.clear();
        result.ok = m_decoder.decode(packet, m_frame);
        std::size_t const frames = static_cast<std::size_t>(m_decoder.frames_per_block());
        if (!result.ok)
            m_frame.assign(frames * static_cast<std::size_t>(m_decoder.channels()), 0.0f);
        // The rate the blocks come out at can double once SBR is met in the stream.
        if (m_decoder.output_rate() != m_resampler_rate) {
            m_resampler_rate = m_decoder.output_rate();
            m_resampler = Resampler(output_channels, m_resampler_rate, output_rate);
        }
        mix_down(frames);
        m_resampler.resample(m_stereo, out);
        return result;
    }
    void reset() override
    {
        m_decoder.reset();
        m_resampler.reset();
    }

private:
    void mix_down(std::size_t frames)
    {
        // A single channel with parametric stereo comes out as a pair.
        int const channels = m_decoder.channels();
        int const layout = m_config.channel_configuration == 1 && channels == 2 ? 2 : m_config.channel_configuration;
        m_stereo.assign(frames * 2, 0.0f);
        float const k = 0.7071f;
        if (m_frame.size() < frames * static_cast<std::size_t>(channels))
            m_frame.resize(frames * static_cast<std::size_t>(channels), 0.0f);
        for (std::size_t i = 0; i < frames; ++i) {
            float const* s = m_frame.data() + i * static_cast<std::size_t>(channels);
            float left = 0, right = 0;
            switch (layout) {
            case 1:
                left = right = s[0];
                break;
            case 2:
                left = s[0];
                right = s[1];
                break;
            case 3: // C, L, R
                left = s[1] + k * s[0];
                right = s[2] + k * s[0];
                break;
            case 4: // C, L, R, S
                left = s[1] + k * (s[0] + s[3]);
                right = s[2] + k * (s[0] + s[3]);
                break;
            case 5: // C, L, R, Ls, Rs
            case 6: // and LFE, left out of the mix as players leave it
                left = s[1] + k * (s[0] + s[3]);
                right = s[2] + k * (s[0] + s[4]);
                break;
            case 7: // C, Lc, Rc, L, R, Ls, Rs, LFE
                left = s[3] + k * (s[0] + s[1] + s[5]);
                right = s[4] + k * (s[0] + s[2] + s[6]);
                break;
            default:
                left = s[0];
                right = channels > 1 ? s[1] : s[0];
                break;
            }
            // Room for the mix: more than two channels are held back by 3 dB.
            float const headroom = channels > 2 ? k : 1.0f;
            m_stereo[2 * i] = left * headroom;
            m_stereo[2 * i + 1] = right * headroom;
        }
    }

    AacDecoder m_decoder;
    AacConfig m_config;
    Resampler m_resampler;
    int m_resampler_rate;
    std::vector<float> m_frame;
    std::vector<float> m_stereo;
};

// MP3: mono played on both sides, then brought to the speakers' rate.
// The rate is the stream's own; one that changes mid-stream (a file glued
// from two) changes the resampler with it.
class Mp3AudioDecoder final : public AudioDecoder {
public:
    explicit Mp3AudioDecoder(int rate)
        : m_rate(rate > 0 ? rate : 44100)
        , m_resampler(output_channels, m_rate, output_rate)
    {
    }
    int native_rate() const override { return m_rate; }
    Result decode(std::span<std::uint8_t const> packet, std::vector<float>& out) override
    {
        m_frame.clear();
        Mp3Decoder::Result const r = m_decoder.decode(packet, m_frame);
        Result result;
        result.ok = r.ok;
        if (r.frames == 0) {
            // Not a frame at all: a frame's worth of silence at the stream's rate.
            result.input_frames = 1152;
            m_stereo.assign(2 * 1152, 0.0f);
        } else {
            result.input_frames = static_cast<std::size_t>(r.frames);
            if (r.sample_rate != m_rate) {
                m_rate = r.sample_rate;
                m_resampler = Resampler(output_channels, m_rate, output_rate);
            }
            std::size_t const frames = static_cast<std::size_t>(r.frames);
            m_stereo.resize(frames * 2);
            for (std::size_t i = 0; i < frames; ++i) {
                if (r.channels == 1) {
                    m_stereo[2 * i] = m_stereo[2 * i + 1] = m_frame[i];
                } else {
                    m_stereo[2 * i] = m_frame[2 * i];
                    m_stereo[2 * i + 1] = m_frame[2 * i + 1];
                }
            }
        }
        m_resampler.resample(m_stereo, out);
        return result;
    }
    void reset() override
    {
        m_decoder.reset();
        m_resampler.reset();
    }

private:
    int m_rate;
    Mp3Decoder m_decoder;
    Resampler m_resampler;
    std::vector<float> m_frame;
    std::vector<float> m_stereo;
};

// Brings any number of channels to two: mono to both sides, stereo as it
// is, and the standard layouts of Vorbis and FLAC (front, centre, LFE,
// rear and side in their order) by ITU-R BS.775's weights, the centre and
// surrounds at -3 dB, the LFE left out as players leave it, and the whole
// held back 3 dB for room.
void mix_to_stereo(float const* in, int channels, std::size_t frames, std::vector<float>& stereo)
{
    stereo.resize(frames * 2);
    float const k = 0.7071f;
    for (std::size_t i = 0; i < frames; ++i) {
        float const* s = in + i * static_cast<std::size_t>(channels);
        float left = 0, right = 0;
        switch (channels) {
        case 1: left = right = s[0]; break;
        case 2: left = s[0]; right = s[1]; break;
        case 3: left = s[0] + k * s[2]; right = s[1] + k * s[2]; break; // L R C
        case 4: left = s[0] + k * s[2]; right = s[1] + k * s[3]; break; // FL FR BL BR
        case 5: left = s[0] + k * (s[2] + s[3]); right = s[1] + k * (s[2] + s[4]); break; // FL FR FC BL BR
        case 6: left = s[0] + k * (s[2] + s[4]); right = s[1] + k * (s[2] + s[5]); break; // FL FR FC LFE BL BR
        case 7: left = s[0] + k * (s[2] + s[4] + s[5]); right = s[1] + k * (s[2] + s[4] + s[6]); break; // FL FR FC LFE BC SL SR
        default: left = s[0] + k * (s[2] + s[4] + s[6]); right = s[1] + k * (s[2] + s[5] + s[7]); break; // FL FR FC LFE BL BR SL SR
        }
        float const headroom = channels > 2 ? k : 1.0f;
        stereo[2 * i] = left * headroom;
        stereo[2 * i + 1] = right * headroom;
    }
}

// FLAC: whole numbers to floats, any layout mixed to two, then brought to
// the speakers' rate.
class FlacAudioDecoder final : public AudioDecoder {
public:
    explicit FlacAudioDecoder(FlacStreamInfo const& info)
        : m_decoder(info)
        , m_info(info)
        , m_resampler(output_channels, info.sample_rate, output_rate)
    {
    }
    int native_rate() const override { return m_info.sample_rate; }
    Result decode(std::span<std::uint8_t const> packet, std::vector<float>& out) override
    {
        m_frame.clear();
        FlacDecoder::Result const r = m_decoder.decode(packet, m_frame);
        Result result;
        result.ok = r.ok;
        int const channels = r.channels > 0 ? r.channels : m_info.channels;
        std::size_t const frames = static_cast<std::size_t>(r.frames > 0 ? r.frames : m_info.max_block);
        result.input_frames = frames;
        if (m_frame.size() < frames * static_cast<std::size_t>(channels))
            m_frame.resize(frames * static_cast<std::size_t>(channels), 0.0f);
        mix_to_stereo(m_frame.data(), channels, frames, m_stereo);
        m_resampler.resample(m_stereo, out);
        return result;
    }
    void reset() override { m_resampler.reset(); }

private:
    FlacDecoder m_decoder;
    FlacStreamInfo m_info;
    Resampler m_resampler;
    std::vector<float> m_frame;
    std::vector<float> m_stereo;
};

// Vorbis: set up from its three headers (Matroska's Xiph lacing), each
// packet's samples mixed to two channels and brought to the speakers' rate.
// The first packet after a start or a seek gives none: it is the window
// the next overlaps.
class VorbisAudioDecoder final : public AudioDecoder {
public:
    VorbisAudioDecoder(VorbisDecoder decoder)
        : m_decoder(std::move(decoder))
        , m_resampler(output_channels, m_decoder.sample_rate(), output_rate)
    {
    }
    int native_rate() const override { return m_decoder.sample_rate(); }
    Result decode(std::span<std::uint8_t const> packet, std::vector<float>& out) override
    {
        m_frame.clear();
        VorbisDecoder::Result const r = m_decoder.decode(packet, m_frame);
        Result result;
        result.ok = r.ok;
        // Timed by half its block when it gave nothing (the first), so the
        // reader moves past it.
        result.input_frames = static_cast<std::size_t>(r.frames > 0 ? r.frames : std::max(r.block / 2, m_decoder.short_block() / 2));
        if (r.frames > 0) {
            vorbis_to_wave_order(m_frame.data(), m_decoder.channels(), static_cast<std::size_t>(r.frames));
            mix_to_stereo(m_frame.data(), m_decoder.channels(), static_cast<std::size_t>(r.frames), m_stereo);
            m_resampler.resample(m_stereo, out);
        }
        return result;
    }
    void reset() override
    {
        m_decoder.reset();
        m_resampler.reset();
    }

private:
    VorbisDecoder m_decoder;
    Resampler m_resampler;
    std::vector<float> m_frame;
    std::vector<float> m_stereo;
};

} // namespace

bool audio_codec_supported(std::string const& codec_id)
{
    return codec_id == "A_OPUS" || codec_id == "A_AAC" || codec_id == "A_MPEG/L3" || codec_id == "A_FLAC" || codec_id == "A_VORBIS";
}

std::unique_ptr<AudioDecoder> open_audio_decoder(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)
{
    if (codec_id == "A_OPUS")
        return std::make_unique<OpusAudioDecoder>();
    if (codec_id == "A_AAC") {
        std::optional<AacConfig> const config = parse_aac_config(codec_private);
        if (!config) {
            error = "the AAC configuration is not one this decoder reads";
            return nullptr;
        }
        return std::make_unique<AacAudioDecoder>(*config);
    }
    if (codec_id == "A_VORBIS") {
        std::optional<std::vector<std::vector<std::uint8_t>>> const headers = split_xiph_laced(codec_private);
        VorbisDecoder decoder;
        bool ok = headers && headers->size() == 3;
        for (std::size_t i = 0; ok && i < 3; ++i)
            ok = decoder.header((*headers)[i]);
        if (!ok || !decoder.ready()) {
            error = "the Vorbis headers are not ones this decoder reads";
            return nullptr;
        }
        return std::make_unique<VorbisAudioDecoder>(std::move(decoder));
    }
    if (codec_id == "A_FLAC") {
        std::optional<FlacStreamInfo> const info = parse_flac_config(codec_private);
        if (!info) {
            error = "the FLAC configuration has no STREAMINFO this decoder reads";
            return nullptr;
        }
        return std::make_unique<FlacAudioDecoder>(*info);
    }
    if (codec_id == "A_MPEG/L3") {
        // The rate is read from the first frame's header; until then the
        // track's (every frame carries its own).
        return std::make_unique<Mp3AudioDecoder>(0);
    }
    error = "no decoder for " + codec_id;
    return nullptr;
}

}
