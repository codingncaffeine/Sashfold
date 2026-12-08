#include "Test.h"

#include "media/Aac.h"
#include "media/Mp3.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

// The MP3 decoder over files LAME encoded (tools/mp3-make-tests.sh) at
// each family of sampling rates — MPEG-1, MPEG-2 and MPEG-2.5 — in stereo,
// joint stereo and mono, constant and variable bit rate, with clicks that
// make the encoder switch to short blocks, and streams written field by
// field with what LAME never uses; each is decoded and compared
// sample by sample with ffmpeg's decoding of the same file. Two float
// decoders agree to better than 90 dB; a wrong codebook, scalefactor band
// or window shows as a ratio near zero. The stream parser is checked by
// feeding a file a byte at a time and behind a tag and junk.

using namespace sashfold;

namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes read_file(std::string const& path)
{
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::vector<media::WebmFrame> frames_of(Bytes const& file, std::size_t step, media::MpegAudioParser& parser)
{
    std::vector<media::WebmFrame> frames;
    for (std::size_t at = 0; at < file.size(); at += step) {
        CHECK(parser.append(std::span(file).subspan(at, std::min(step, file.size() - at))));
        for (media::WebmFrame& f : parser.take_frames())
            frames.push_back(std::move(f));
    }
    return frames;
}

void check_file(std::string const& folder, std::string const& name, int channels, int rate, bool tagged = true, double min_db = 90)
{
    Bytes const file = read_file(folder + "/" + name + ".mp3");
    Bytes const truth_bytes = read_file(folder + "/" + name + ".f32");
    CHECK(!file.empty() && !truth_bytes.empty());
    if (file.empty() || truth_bytes.empty())
        return;
    std::vector<float> truth(truth_bytes.size() / 4);
    std::memcpy(truth.data(), truth_bytes.data(), truth.size() * 4);

    media::MpegAudioParser parser;
    std::vector<media::WebmFrame> const frames = frames_of(file, file.size(), parser);
    CHECK(parser.has_init());
    CHECK_EQ(parser.track().codec_id, std::string("A_MPEG/L3"));
    CHECK_EQ(static_cast<int>(parser.track().channels), channels);
    CHECK_EQ(static_cast<int>(parser.track().sample_rate), rate);
    // LAME writes its Xing frame only where a frame has room for it (not
    // at the lowest bit rates); without it ffmpeg trims nothing.
    CHECK_EQ(parser.info().has_value(), tagged);
    if (parser.info())
        CHECK(parser.info()->frames && *parser.info()->frames == frames.size());

    // The same frames when the bytes come one at a time.
    media::MpegAudioParser trickle;
    std::vector<media::WebmFrame> const trickled = frames_of(file, 1, trickle);
    CHECK_EQ(trickled.size(), frames.size());
    bool same = trickled.size() == frames.size();
    for (std::size_t i = 0; same && i < frames.size(); ++i)
        same = trickled[i].data == frames[i].data && trickled[i].time_ns == frames[i].time_ns;
    CHECK(same);

    media::Mp3Decoder decoder;
    std::vector<float> ours;
    int failed = 0;
    for (media::WebmFrame const& frame : frames) {
        media::Mp3Decoder::Result const r = decoder.decode(frame.data, ours);
        if (!r.ok)
            ++failed;
        CHECK_EQ(r.channels, channels);
        CHECK_EQ(r.sample_rate, rate);
    }
    CHECK_EQ(failed, 0);
    // ffmpeg takes off the encoder's delay (and the decoder's own 529
    // samples) as LAME's tag says; ours begins at the first frame.
    std::size_t const offset = parser.info() ? static_cast<std::size_t>(parser.info()->encoder_delay + 529) * static_cast<std::size_t>(channels) : 0;
    CHECK(ours.size() > offset);
    std::size_t const n = std::min(truth.size(), ours.size() - offset);
    CHECK(n + static_cast<std::size_t>(channels) * 1152 >= truth.size());
    double signal = 0, noise = 0;
    for (std::size_t i = 0; i < n; ++i) {
        double const t = static_cast<double>(truth[i]);
        double const d = t - static_cast<double>(ours[offset + i]);
        signal += t * t;
        noise += d * d;
    }
    double const db = noise == 0 ? 200 : 10 * std::log10(signal / noise);
    std::printf("  %-18s %zu frames, %.1f dB\n", name.c_str(), frames.size(), db);
    CHECK(db > min_db);
}

// AAC in ADTS: the same parser hands each raw block, with the
// AudioSpecificConfig the first header implies, to the AAC decoder; two
// float AAC decoders agree to better than 60 dB (as test_aac holds them).
void check_adts(std::string const& folder, std::string const& name, int channels, int rate)
{
    Bytes const file = read_file(folder + "/" + name + ".aac");
    Bytes const truth_bytes = read_file(folder + "/" + name + ".f32");
    CHECK(!file.empty() && !truth_bytes.empty());
    if (file.empty() || truth_bytes.empty())
        return;
    std::vector<float> truth(truth_bytes.size() / 4);
    std::memcpy(truth.data(), truth_bytes.data(), truth.size() * 4);
    CHECK(media::MpegAudioParser::sniff(std::span(file).first(8)));
    media::MpegAudioParser parser;
    std::vector<media::WebmFrame> const frames = frames_of(file, 1, parser);
    CHECK(parser.has_init());
    CHECK_EQ(parser.track().codec_id, std::string("A_AAC"));
    std::optional<media::AacConfig> const config = media::parse_aac_config(parser.track().codec_private);
    CHECK(config && config->channels == channels && config->sample_rate == rate);
    if (!config)
        return;
    CHECK(frames.size() >= 20);
    // The length a file of this size implies, from the frames read: within
    // a frame of what they are.
    std::optional<double> const length = parser.duration_for_size(file.size());
    double const frames_seconds = static_cast<double>(frames.size()) * 1024.0 / rate;
    CHECK(length && std::abs(*length - frames_seconds) < 1024.0 / rate);
    media::AacDecoder decoder(*config);
    std::vector<float> ours, block;
    int failed = 0;
    for (media::WebmFrame const& frame : frames) {
        block.clear();
        if (!decoder.decode(frame.data, block))
            ++failed;
        ours.insert(ours.end(), block.begin(), block.end());
    }
    CHECK_EQ(failed, 0);
    std::size_t const n = std::min(truth.size(), ours.size());
    CHECK(n + 1024u * static_cast<std::size_t>(channels) >= truth.size());
    double signal = 0, noise = 0;
    for (std::size_t i = 0; i < n; ++i) {
        double const t = static_cast<double>(truth[i]);
        double const d = t - static_cast<double>(ours[i]);
        signal += t * t;
        noise += d * d;
    }
    double const db = noise == 0 ? 200 : 10 * std::log10(signal / noise);
    std::printf("  %-18s %zu frames, %.1f dB\n", name.c_str(), frames.size(), db);
    CHECK(db > 60);
}

void check_parser_resync(std::string const& folder)
{
    Bytes const file = read_file(folder + "/joint-44k.mp3");
    if (file.empty())
        return;
    media::MpegAudioParser plain;
    std::size_t const plain_frames = frames_of(file, file.size(), plain).size();
    // An ID3v2 tag of 300 bytes whose body holds a false sync, then junk
    // that looks like a header before the first frame, then an ID3v1 tag.
    Bytes tagged = { 'I', 'D', '3', 4, 0, 0, 0, 0, 2, 44 };
    tagged.resize(tagged.size() + 300, 0);
    tagged[50] = 0xFF;
    tagged[51] = 0xFB;
    tagged[52] = 0x90;
    tagged.insert(tagged.end(), { 0xFF, 0xFB, 0x90, 0x44, 1, 2, 3 });
    tagged.insert(tagged.end(), file.begin(), file.end());
    Bytes v1(128, 0);
    std::memcpy(v1.data(), "TAG", 3);
    tagged.insert(tagged.end(), v1.begin(), v1.end());
    media::MpegAudioParser parser;
    std::vector<media::WebmFrame> const frames = frames_of(tagged, 1000, parser);
    CHECK_EQ(frames.size(), plain_frames);
    CHECK(parser.info().has_value());

    // Not MPEG audio at all: given up on.
    Bytes noise(400 * 1024);
    std::uint32_t seed = 1;
    for (std::uint8_t& b : noise) {
        seed = seed * 1103515245u + 12345u;
        b = static_cast<std::uint8_t>((seed >> 16) & 0x7F);
    }
    media::MpegAudioParser not_audio;
    CHECK(!not_audio.append(noise));
    CHECK(!not_audio.has_init());
    CHECK(!media::MpegAudioParser::sniff(std::span(noise).first(8)));
    CHECK(media::MpegAudioParser::sniff(std::span(file).first(8)));
}

void check_headers()
{
    // 128 kb/s, 44.1 kHz, joint stereo, no padding: 417 bytes.
    std::uint8_t const a[4] = { 0xFF, 0xFB, 0x90, 0x44 };
    auto h = media::parse_mpeg_audio_header(a);
    CHECK(h && h->version == 1 && h->bitrate == 128000 && h->sample_rate == 44100 && h->frame_bytes == 417 && h->mode == 1 && h->samples == 1152);
    // MPEG-2.5, 8 kHz, 16 kb/s, mono: 72 * 16000 / 8000 = 144 bytes.
    std::uint8_t const b[4] = { 0xFF, 0xE3, 0x28, 0xC4 };
    h = media::parse_mpeg_audio_header(b);
    CHECK(h && h->version == 3 && h->sample_rate == 8000 && h->bitrate == 16000 && h->frame_bytes == 144 && h->channels() == 1 && h->samples == 576);
    // Layer II, the free format, a reserved rate, ADTS: none of them.
    std::uint8_t const layer2[4] = { 0xFF, 0xFD, 0x90, 0x44 };
    std::uint8_t const free_format[4] = { 0xFF, 0xFB, 0x00, 0x44 };
    std::uint8_t const reserved_rate[4] = { 0xFF, 0xFB, 0x9C, 0x44 };
    std::uint8_t const adts[4] = { 0xFF, 0xF1, 0x50, 0x80 };
    CHECK(!media::parse_mpeg_audio_header(layer2));
    CHECK(!media::parse_mpeg_audio_header(free_format));
    CHECK(!media::parse_mpeg_audio_header(reserved_rate));
    CHECK(!media::parse_mpeg_audio_header(adts));
}

void check_broken_frames(std::string const& folder)
{
    Bytes const file = read_file(folder + "/vbr-44k.mp3");
    if (file.empty())
        return;
    media::MpegAudioParser parser;
    std::vector<media::WebmFrame> frames = frames_of(file, file.size(), parser);
    // Every frame cut short, and every frame with its body scrambled: the
    // decoder must not read past what it was given, nor fault.
    media::Mp3Decoder decoder;
    std::vector<float> out;
    std::uint32_t seed = 9;
    for (media::WebmFrame const& f : frames) {
        for (std::size_t cut : { std::size_t(3), std::size_t(10), f.data.size() / 2 }) {
            std::vector<std::uint8_t> shorter(f.data.begin(), f.data.begin() + static_cast<std::ptrdiff_t>(std::min(cut, f.data.size())));
            decoder.decode(shorter, out);
        }
        std::vector<std::uint8_t> scrambled = f.data;
        for (std::size_t i = 4; i < scrambled.size(); ++i) {
            seed = seed * 1103515245u + 12345u;
            scrambled[i] = static_cast<std::uint8_t>(seed >> 16);
        }
        decoder.decode(scrambled, out);
    }
    bool finite = true;
    for (float v : out)
        finite = finite && std::isfinite(v);
    CHECK(finite);
}

}

int main(int argc, char** argv)
{
    std::string const folder = argc > 1 ? argv[1] : "fixtures/media/mp3";
    check_headers();
    check_file(folder, "joint-44k", 2, 44100);
    check_file(folder, "stereo-48k", 2, 48000);
    check_file(folder, "mono-32k", 1, 32000);
    check_file(folder, "vbr-44k", 2, 44100);
    check_file(folder, "lsf-22k", 2, 22050);
    check_file(folder, "lsf-24k-mono", 1, 24000, false);
    check_file(folder, "lsf-16k", 2, 16000);
    check_file(folder, "mpeg25-11k", 2, 11025);
    check_file(folder, "mpeg25-12k-mono", 1, 12000, false);
    check_file(folder, "mpeg25-8k-mono", 1, 8000, false);
    // Written field by field (tools/mp3-craft.py): intensity stereo, mixed
    // blocks and shared scalefactors, which LAME never writes.
    check_file(folder, "crafted-mpeg1", 2, 44100, false);
    check_file(folder, "crafted-lsf", 2, 22050, false);
    check_file(folder, "crafted-mpeg25", 2, 12000, false);
    check_adts(folder, "adts-44k", 2, 44100);
    check_adts(folder, "adts-48k-mono", 1, 48000);
    check_parser_resync(folder);
    check_broken_frames(folder);
    return test::report("mp3");
}
