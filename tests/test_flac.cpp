#include "Test.h"

#include "media/Flac.h"
#include "media/Mp4.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

// The FLAC parser and decoder over files the reference encoder wrote
// (tools/flac-make-tests.sh): 8, 16 and 24 bits, mono to 5.1, rates from
// 8 to 96 kHz, mid/side and the other stereo modes, wasted bits, verbatim
// subframes and escaped partitions, small blocks, a padding block before
// the frames. FLAC is lossless: every sample is the reference decoder's,
// exactly. The parser is fed whole and seven bytes at a time; damaged
// frames are refused by their CRC, never read past.

using namespace sashfold;

namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes read_file(std::string const& path)
{
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::vector<media::WebmFrame> frames_of(Bytes const& file, std::size_t step, media::FlacParser& parser)
{
    std::vector<media::WebmFrame> frames;
    for (std::size_t at = 0; at < file.size(); at += step) {
        CHECK(parser.append(std::span(file).subspan(at, std::min(step, file.size() - at))));
        for (media::WebmFrame& f : parser.take_frames())
            frames.push_back(std::move(f));
    }
    return frames;
}

void check_file(std::string const& folder, std::string const& name, int channels, int bits, int rate)
{
    Bytes const file = read_file(folder + "/" + name + ".flac");
    Bytes const raw = read_file(folder + "/" + name + ".raw");
    CHECK(!file.empty() && !raw.empty());
    if (file.empty() || raw.empty())
        return;
    CHECK(media::FlacParser::sniff(std::span(file).first(8)));
    media::FlacParser parser;
    std::vector<media::WebmFrame> const frames = frames_of(file, file.size(), parser);
    CHECK(parser.has_init());
    CHECK_EQ(parser.track().codec_id, std::string("A_FLAC"));
    std::optional<media::FlacStreamInfo> const info = media::parse_flac_config(parser.track().codec_private);
    CHECK(info && info->channels == channels && info->bits == bits && info->sample_rate == rate);
    if (!info)
        return;
    int const width = (bits + 7) / 8;
    std::size_t const samples = raw.size() / static_cast<std::size_t>(width);
    CHECK_EQ(info->total_samples * static_cast<std::uint64_t>(channels), static_cast<std::uint64_t>(samples));

    media::FlacParser trickle;
    std::vector<media::WebmFrame> const trickled = frames_of(file, 7, trickle);
    bool same = trickled.size() == frames.size();
    for (std::size_t i = 0; same && i < frames.size(); ++i)
        same = trickled[i].data == frames[i].data && trickled[i].time_ns == frames[i].time_ns;
    if (!same) {
        std::printf("  %s: trickled %zu frames, whole %zu\n", name.c_str(), trickled.size(), frames.size());
        for (std::size_t i = 0; i < std::min(frames.size(), trickled.size()); ++i)
            if (trickled[i].data.size() != frames[i].data.size())
                std::printf("    frame %zu: %zu vs %zu bytes\n", i, trickled[i].data.size(), frames[i].data.size());
    }
    CHECK(same);

    media::FlacDecoder decoder(*info);
    std::vector<std::int32_t> ours;
    int failed = 0;
    for (media::WebmFrame const& frame : frames) {
        media::FlacDecoder::Result const r = decoder.decode(frame.data, ours);
        if (!r.ok)
            ++failed;
    }
    CHECK_EQ(failed, 0);
    CHECK_EQ(ours.size(), samples);
    std::size_t differ = 0;
    for (std::size_t i = 0; i < std::min(samples, ours.size()); ++i) {
        std::int32_t truth = 0;
        for (int b = width - 1; b >= 0; --b)
            truth = static_cast<std::int32_t>((static_cast<std::uint32_t>(truth) << 8) | raw[i * static_cast<std::size_t>(width) + static_cast<std::size_t>(b)]);
        truth = static_cast<std::int32_t>(static_cast<std::uint32_t>(truth) << (32 - 8 * width)) >> (32 - 8 * width);
        if (truth != ours[i])
            ++differ;
    }
    std::printf("  %-16s %zu frames, %zu samples, %zu differ\n", name.c_str(), frames.size(), samples, differ);
    CHECK_EQ(differ, std::size_t(0));
}

// The same stream in MP4 (ffmpeg's copy): the dfLa box's metadata blocks
// configure the decoder, and the samples are the reference decoder's.
void check_mp4(std::string const& folder)
{
    Bytes const file = read_file(folder + "/stereo16-44k.mp4");
    Bytes const raw = read_file(folder + "/stereo16-44k.raw");
    CHECK(!file.empty() && !raw.empty());
    if (file.empty() || raw.empty())
        return;
    media::Mp4Parser parser;
    CHECK(parser.append(file));
    media::Mp4Track const* audio = nullptr;
    for (media::Mp4Track const& t : parser.init().tracks)
        if (t.kind == media::Mp4Track::Kind::Audio)
            audio = &t;
    CHECK(audio && audio->codec_id == "A_FLAC");
    if (!audio)
        return;
    std::optional<media::FlacStreamInfo> const info = media::parse_flac_config(audio->codec_private);
    CHECK(info && info->channels == 2 && info->bits == 16 && info->sample_rate == 44100);
    if (!info)
        return;
    media::FlacDecoder decoder(*info);
    std::vector<std::int32_t> ours;
    for (media::Mp4Frame const& frame : parser.take_frames())
        CHECK(decoder.decode(frame.data, ours).ok);
    std::size_t differ = ours.size() == raw.size() / 2 ? 0 : 1;
    for (std::size_t i = 0; i < std::min(ours.size(), raw.size() / 2); ++i)
        if (static_cast<std::int16_t>(raw[2 * i] | (raw[2 * i + 1] << 8)) != ours[i])
            ++differ;
    CHECK_EQ(differ, std::size_t(0));
}

void check_damage(std::string const& folder)
{
    Bytes const file = read_file(folder + "/stereo16-44k.flac");
    if (file.empty())
        return;
    media::FlacParser parser;
    std::vector<media::WebmFrame> frames = frames_of(file, file.size(), parser);
    std::optional<media::FlacStreamInfo> const info = media::parse_flac_config(parser.track().codec_private);
    if (!info || frames.empty())
        return;
    media::FlacDecoder decoder(*info);
    std::vector<std::int32_t> out;
    std::uint32_t seed = 5;
    int refused = 0;
    for (media::WebmFrame const& f : frames) {
        std::vector<std::uint8_t> bad = f.data;
        for (std::size_t i = 20; i < bad.size(); i += 37) {
            seed = seed * 1103515245u + 12345u;
            bad[i] ^= static_cast<std::uint8_t>(seed >> 16) | 1u;
        }
        if (!decoder.decode(bad, out).ok)
            ++refused;
        std::vector<std::uint8_t> shorter(f.data.begin(), f.data.begin() + static_cast<std::ptrdiff_t>(f.data.size() / 2));
        (void)decoder.decode(shorter, out);
    }
    CHECK_EQ(refused, static_cast<int>(frames.size()));

    // A frame damaged inside the file: passed over once the search reaches
    // the longest a frame may be, and every frame after it found as before,
    // whether the file comes whole or in pieces.
    if (frames.size() >= 4) {
        Bytes damaged = file;
        std::size_t offset = 0;
        for (std::size_t i = 0; i < 2; ++i)
            offset += frames[i].data.size();
        std::size_t const start = file.size() - [&] { std::size_t rest = 0; for (auto const& f : frames) rest += f.data.size(); return rest; }() + offset;
        for (std::size_t i = start + 40; i < start + frames[2].data.size() - 4; i += 53)
            damaged[i] ^= 0x5A;
        for (std::size_t step : { damaged.size(), std::size_t(31) }) {
            media::FlacParser again;
            std::vector<media::WebmFrame> const found = frames_of(damaged, step, again);
            CHECK_EQ(found.size(), frames.size() - 1);
            bool rest_same = found.size() == frames.size() - 1;
            for (std::size_t i = 3; rest_same && i < frames.size(); ++i)
                rest_same = found[i - 1].data == frames[i].data;
            CHECK(rest_same);
        }
    }
    // Not FLAC: given up on at once.
    Bytes not_flac = { 'R', 'I', 'F', 'F', 0, 0, 0, 0 };
    media::FlacParser refuses;
    CHECK(!refuses.append(not_flac));
}

// A stream that ends in silence: its frames are eleven bytes each, shorter
// than the longest header. None of them is lost, however the bytes come.
void check_silent_end()
{
    int const blocks = 5, block = 4096;
    int const total = blocks * block;
    Bytes file = { 'f', 'L', 'a', 'C', 0x80, 0, 0, 34, 0x10, 0x00, 0x10, 0x00, 0, 0, 0, 0, 0, 0 };
    // 44,100 Hz, one channel, 16 bits, and the number of samples.
    for (int const byte : { 0x0A, 0xC4, 0x40, 0xF0, 0, 0, total >> 8, total & 0xFF })
        file.push_back(static_cast<std::uint8_t>(byte));
    file.resize(file.size() + 16); // no MD5
    for (int n = 0; n < blocks; ++n) {
        Bytes frame = { 0xFF, 0xF8, 0xC9, 0x08, static_cast<std::uint8_t>(n) };
        int crc = 0; // the header's CRC-8
        for (std::uint8_t const byte : frame) {
            crc ^= byte;
            for (int bit = 0; bit < 8; ++bit)
                crc = (crc & 0x80) != 0 ? ((crc << 1) ^ 0x07) & 0xFF : crc << 1;
        }
        frame.push_back(static_cast<std::uint8_t>(crc));
        frame.insert(frame.end(), { 0x00, 0x00, 0x00 }); // one constant subframe: 0
        std::uint16_t const sum = media::flac_crc16(frame);
        frame.push_back(static_cast<std::uint8_t>(sum >> 8));
        frame.push_back(static_cast<std::uint8_t>(sum & 0xFF));
        file.insert(file.end(), frame.begin(), frame.end());
    }
    for (std::size_t const step : { file.size(), std::size_t(1), std::size_t(7) }) {
        media::FlacParser parser;
        std::vector<media::WebmFrame> const frames = frames_of(file, step, parser);
        CHECK_EQ(frames.size(), std::size_t(blocks));
        for (media::WebmFrame const& f : frames)
            CHECK_EQ(f.data.size(), std::size_t(11));
    }
}

}

int main(int argc, char** argv)
{
    std::string const folder = argc > 1 ? argv[1] : "fixtures/media/flac";
    check_file(folder, "stereo16-44k", 2, 16, 44100);
    check_file(folder, "hires24-96k", 2, 24, 96000);
    check_file(folder, "mono8-8k", 1, 8, 8000);
    check_file(folder, "surround6-48k", 6, 16, 48000);
    check_file(folder, "wasted-bits", 2, 16, 44100);
    check_file(folder, "white-noise", 2, 16, 44100);
    check_file(folder, "small-blocks", 2, 16, 44100);
    check_mp4(folder);
    check_damage(folder);
    check_silent_end();
    return test::report("flac");
}
