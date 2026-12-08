#include "media/DecodeAudio.h"

#include "media/Aac.h"
#include "media/Flac.h"
#include "media/Mp3.h"
#include "media/Opus.h"
#include "media/StreamBuffer.h"
#include "media/Vorbis.h"
#include "media/Wav.h"

#include <algorithm>

namespace sashfold::media {

namespace {

void deinterleave(std::vector<float> const& interleaved, int channels, DecodedAudio& out)
{
    if (channels <= 0)
        return;
    if (out.channels.empty())
        out.channels.resize(static_cast<std::size_t>(channels));
    std::size_t const frames = interleaved.size() / static_cast<std::size_t>(channels);
    for (int c = 0; c < channels && c < static_cast<int>(out.channels.size()); ++c) {
        auto& dst = out.channels[static_cast<std::size_t>(c)];
        dst.reserve(dst.size() + frames);
        for (std::size_t i = 0; i < frames; ++i)
            dst.push_back(interleaved[i * static_cast<std::size_t>(channels) + static_cast<std::size_t>(c)]);
    }
}

void trim(DecodedAudio& out, std::size_t front, std::size_t back)
{
    for (auto& ch : out.channels) {
        std::size_t const f = std::min(front, ch.size());
        ch.erase(ch.begin(), ch.begin() + static_cast<std::ptrdiff_t>(f));
        std::size_t const b = std::min(back, ch.size());
        ch.resize(ch.size() - b);
    }
}

} // namespace

std::optional<DecodedAudio> decode_audio_file(std::span<std::uint8_t const> bytes, std::string& error)
{
    DecodedAudio out;
    if (looks_like_wav(bytes)) {
        std::optional<Sound> const sound = decode_wav(bytes, std::size_t(1) << 31);
        if (!sound) {
            error = "the WAVE file does not decode";
            return std::nullopt;
        }
        out.sample_rate = static_cast<int>(sound->rate);
        deinterleave(sound->samples, static_cast<int>(sound->channels), out);
        return out;
    }
    StreamBuffer buffer;
    if (!buffer.append(bytes).ok && !buffer.has_init()) {
        error = "the data is not in a format this engine decodes";
        return std::nullopt;
    }
    StreamBuffer::Track const* track = buffer.track_of(WebmTrack::Kind::Audio);
    if (!track) {
        error = "the file has no sound";
        return std::nullopt;
    }
    std::string const& codec = track->description.codec_id;
    std::vector<float> frame;
    if (codec == "A_MPEG/L3") {
        Mp3Decoder decoder;
        int channels = 0;
        for (auto const& [time, coded] : track->frames) {
            frame.clear();
            Mp3Decoder::Result const r = decoder.decode(coded.data, frame);
            if (r.channels == 0)
                continue;
            if (channels == 0) {
                channels = r.channels;
                out.sample_rate = r.sample_rate;
            }
            if (r.channels == channels)
                deinterleave(frame, channels, out);
        }
        // LAME's tag: its delay plus the decoder's own 529 samples, and its padding.
        MpegAudioParser info_reader;
        info_reader.append(bytes);
        if (info_reader.info() && info_reader.info()->encoder_delay > 0)
            trim(out, static_cast<std::size_t>(info_reader.info()->encoder_delay + 529),
                static_cast<std::size_t>(std::max(0, info_reader.info()->encoder_padding - 529)));
    } else if (codec == "A_AAC") {
        std::optional<AacConfig> const config = parse_aac_config(track->description.codec_private);
        if (!config) {
            error = "the AAC configuration is not one this engine reads";
            return std::nullopt;
        }
        AacDecoder decoder(*config);
        for (auto const& [time, coded] : track->frames) {
            frame.clear();
            if (decoder.decode(coded.data, frame))
                deinterleave(frame, decoder.channels(), out);
        }
        out.sample_rate = decoder.output_rate();
    } else if (codec == "A_FLAC") {
        std::optional<FlacStreamInfo> const info = parse_flac_config(track->description.codec_private);
        if (!info) {
            error = "the FLAC stream has no STREAMINFO";
            return std::nullopt;
        }
        FlacDecoder decoder(*info);
        for (auto const& [time, coded] : track->frames) {
            frame.clear();
            FlacDecoder::Result const r = decoder.decode(coded.data, frame);
            if (r.channels > 0)
                deinterleave(frame, r.channels, out);
        }
        out.sample_rate = info->sample_rate;
    } else if (codec == "A_VORBIS") {
        std::optional<std::vector<std::vector<std::uint8_t>>> const headers = split_xiph_laced(track->description.codec_private);
        VorbisDecoder decoder;
        bool ok = headers && headers->size() == 3;
        for (std::size_t i = 0; ok && i < 3; ++i)
            ok = decoder.header((*headers)[i]);
        if (!ok) {
            error = "the Vorbis headers do not decode";
            return std::nullopt;
        }
        for (auto const& [time, coded] : track->frames) {
            frame.clear();
            VorbisDecoder::Result const r = decoder.decode(coded.data, frame);
            if (r.frames > 0) {
                vorbis_to_wave_order(frame.data(), decoder.channels(), static_cast<std::size_t>(r.frames));
                deinterleave(frame, decoder.channels(), out);
            }
        }
        out.sample_rate = decoder.sample_rate();
    } else if (codec == "A_OPUS") {
        std::vector<std::uint8_t> const& head = track->description.codec_private;
        int const channels = head.size() >= 10 && head[9] == 1 ? 1 : 2;
        int const pre_skip = head.size() >= 12 ? head[10] | (head[11] << 8) : 0;
        OpusDecoder decoder(channels);
        for (auto const& [time, coded] : track->frames) {
            frame.clear();
            decoder.decode(coded.data, frame);
            deinterleave(frame, channels, out);
        }
        out.sample_rate = 48000;
        trim(out, static_cast<std::size_t>(pre_skip), 0);
    } else {
        error = "no decoder for " + codec;
        return std::nullopt;
    }
    if (out.channels.empty() || out.channels.front().empty() || out.sample_rate <= 0) {
        error = "the file decodes to no sound";
        return std::nullopt;
    }
    return out;
}

}
