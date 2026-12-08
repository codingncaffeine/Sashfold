#include "Test.h"

#include "media/Flac.h"
#include "media/Mdct.h"
#include "media/Ogg.h"
#include "media/Opus.h"
#include "media/Vorbis.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <numbers>
#include <span>
#include <string>
#include <vector>

// Ogg and Vorbis over files from the reference encoder (libvorbis) and
// ffmpeg's own (tools/ogg-make-tests.sh) — stereo, mono and 5.1, with
// clicks that switch the block size — and Opus and FLAC in Ogg, each
// compared sample by sample with ffmpeg's decoding: float decoders agree
// to far better than 60 dB, a fault in a codebook, floor or window shows
// as a ratio near zero. The fast inverse MDCT is checked against the
// direct sum first. The Ogg parser is fed whole and thirteen bytes at a
// time.

using namespace sashfold;

namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes read_file(std::string const& path)
{
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::vector<float> read_floats(std::string const& path)
{
    Bytes const bytes = read_file(path);
    std::vector<float> out(bytes.size() / 4);
    std::memcpy(out.data(), bytes.data(), out.size() * 4);
    return out;
}

void check_imdct()
{
    for (int n : { 64, 256, 2048, 8192 }) {
        media::FastImdct fast(n, 1.0f);
        std::vector<float> in(static_cast<std::size_t>(n / 2));
        std::uint32_t seed = static_cast<std::uint32_t>(n);
        for (float& v : in) {
            seed = seed * 1103515245u + 12345u;
            v = static_cast<float>(static_cast<int>(seed >> 16) % 2001 - 1000) / 1000.0f;
        }
        std::vector<float> out(static_cast<std::size_t>(n));
        fast.run(in.data(), out.data());
        double worst = 0, largest = 0;
        for (int i = 0; i < n; ++i) {
            double sum = 0;
            for (int k = 0; k < n / 2; ++k)
                sum += static_cast<double>(in[static_cast<std::size_t>(k)]) * std::cos(2 * std::numbers::pi / n * (i + 0.5 + n / 4.0) * (k + 0.5));
            worst = std::max(worst, std::abs(sum - static_cast<double>(out[static_cast<std::size_t>(i)])));
            largest = std::max(largest, std::abs(sum));
        }
        CHECK(worst < largest * 1e-5);
    }
}

std::vector<media::WebmFrame> frames_of(Bytes const& file, std::size_t step, media::OggParser& parser)
{
    std::vector<media::WebmFrame> frames;
    for (std::size_t at = 0; at < file.size(); at += step) {
        CHECK(parser.append(std::span(file).subspan(at, std::min(step, file.size() - at))));
        for (media::WebmFrame& f : parser.take_frames())
            frames.push_back(std::move(f));
    }
    return frames;
}

double snr(std::vector<float> const& truth, std::vector<float> const& ours, std::size_t offset, std::size_t& compared)
{
    std::size_t const n = ours.size() > offset ? std::min(truth.size(), ours.size() - offset) : 0;
    compared = n;
    double signal = 0, noise = 0;
    for (std::size_t i = 0; i < n; ++i) {
        double const t = static_cast<double>(truth[i]);
        double const d = t - static_cast<double>(ours[offset + i]);
        signal += t * t;
        noise += d * d;
    }
    return noise == 0 ? 200 : 10 * std::log10(signal / noise);
}

void check_vorbis(std::string const& folder, std::string const& name, int channels, int rate)
{
    Bytes const file = read_file(folder + "/" + name + ".ogg");
    std::vector<float> const truth = read_floats(folder + "/" + name + ".f32");
    CHECK(!file.empty() && !truth.empty());
    if (file.empty())
        return;
    CHECK(media::OggParser::sniff(std::span(file).first(8)));
    media::OggParser parser;
    std::vector<media::WebmFrame> const frames = frames_of(file, file.size(), parser);
    CHECK(parser.has_init());
    CHECK_EQ(parser.track().codec_id, std::string("A_VORBIS"));
    CHECK_EQ(static_cast<int>(parser.track().channels), channels);
    CHECK_EQ(static_cast<int>(parser.track().sample_rate), rate);
    media::OggParser trickle;
    std::vector<media::WebmFrame> const trickled = frames_of(file, 13, trickle);
    bool same = trickled.size() == frames.size();
    for (std::size_t i = 0; same && i < frames.size(); ++i)
        same = trickled[i].data == frames[i].data && trickled[i].time_ns == frames[i].time_ns;
    CHECK(same);
    // The packets are timed one after the other.
    bool ordered = true;
    for (std::size_t i = 1; i < frames.size(); ++i)
        ordered = ordered && frames[i].time_ns >= frames[i - 1].time_ns;
    CHECK(ordered && !frames.empty() && frames.front().time_ns == 0);

    std::optional<std::vector<Bytes>> const headers = media::split_xiph_laced(parser.track().codec_private);
    CHECK(headers && headers->size() == 3);
    if (!headers || headers->size() != 3)
        return;
    media::VorbisDecoder decoder;
    for (Bytes const& h : *headers)
        CHECK(decoder.header(h));
    CHECK(decoder.ready());
    std::vector<float> ours;
    int failed = 0;
    for (media::WebmFrame const& frame : frames)
        if (!decoder.decode(frame.data, ours).ok)
            ++failed;
    CHECK_EQ(failed, 0);
    // ffmpeg writes WAVE's channel order; Vorbis has its own.
    media::vorbis_to_wave_order(ours.data(), channels, ours.size() / static_cast<std::size_t>(channels));
    std::size_t compared = 0;
    double const db = snr(truth, ours, 0, compared);
    double ours_energy = 0, truth_energy = 0;
    for (std::size_t i = 0; i < compared; ++i) {
        ours_energy += static_cast<double>(ours[i]) * static_cast<double>(ours[i]);
        truth_energy += static_cast<double>(truth[i]) * static_cast<double>(truth[i]);
    }
    std::printf("  %-16s %zu packets, %zu of %zu samples, %.1f dB, energy ratio %.4f\n", name.c_str(), frames.size(), compared, truth.size(), db,
        truth_energy > 0 ? ours_energy / truth_energy : 0.0);
    CHECK(compared + 8192u * static_cast<std::size_t>(channels) >= truth.size());
    CHECK(db > 80);
}

void check_opus(std::string const& folder)
{
    Bytes const file = read_file(folder + "/opus-48k.ogg");
    std::vector<float> const truth = read_floats(folder + "/opus-48k.f32");
    if (file.empty())
        return;
    media::OggParser parser;
    std::vector<media::WebmFrame> const frames = frames_of(file, 13, parser);
    CHECK(parser.has_init() && parser.track().codec_id == "A_OPUS");
    if (parser.track().codec_private.size() < 12)
        return;
    int const pre_skip = parser.track().codec_private[10] | (parser.track().codec_private[11] << 8);
    media::OpusDecoder decoder(2);
    std::vector<float> ours;
    for (media::WebmFrame const& frame : frames)
        decoder.decode(frame.data, ours);
    std::size_t compared = 0;
    double const db = snr(truth, ours, static_cast<std::size_t>(pre_skip) * 2, compared);
    std::printf("  opus-48k         %zu packets, pre-skip %d, %.1f dB\n", frames.size(), pre_skip, db);
    CHECK(db > 60);
}

void check_flac(std::string const& folder)
{
    Bytes const file = read_file(folder + "/flac-44k.ogg");
    std::vector<float> const truth = read_floats(folder + "/flac-44k.f32");
    if (file.empty())
        return;
    media::OggParser parser;
    std::vector<media::WebmFrame> const frames = frames_of(file, 13, parser);
    CHECK(parser.has_init() && parser.track().codec_id == "A_FLAC");
    std::optional<media::FlacStreamInfo> const info = media::parse_flac_config(parser.track().codec_private);
    CHECK(info.has_value());
    if (!info)
        return;
    media::FlacDecoder decoder(*info);
    std::vector<float> ours;
    for (media::WebmFrame const& frame : frames)
        CHECK(decoder.decode(frame.data, ours).ok);
    std::size_t compared = 0;
    double const db = snr(truth, ours, 0, compared);
    std::printf("  flac-44k         %zu packets, %.1f dB\n", frames.size(), db);
    CHECK_EQ(compared, truth.size());
    CHECK(db > 140);
}

void check_damage(std::string const& folder)
{
    Bytes file = read_file(folder + "/vorbis-44k.ogg");
    if (file.size() < 2000)
        return;
    // A page's body damaged: its CRC fails, the page is passed over, and the
    // pages after it are read; the decoder never reads past a packet.
    for (std::size_t i = 8000; i < 8100 && i < file.size(); ++i)
        file[i] ^= 0xA5;
    media::OggParser parser;
    std::vector<media::WebmFrame> const frames = frames_of(file, file.size(), parser);
    CHECK(parser.has_init());
    std::optional<std::vector<Bytes>> const headers = media::split_xiph_laced(parser.track().codec_private);
    if (!headers)
        return;
    media::VorbisDecoder decoder;
    for (Bytes const& h : *headers)
        decoder.header(h);
    std::vector<float> out;
    std::uint32_t seed = 3;
    for (media::WebmFrame const& frame : frames) {
        Bytes bad = frame.data;
        for (std::size_t i = 1; i < bad.size(); i += 7) {
            seed = seed * 1103515245u + 12345u;
            bad[i] = static_cast<std::uint8_t>(seed >> 16);
        }
        decoder.decode(bad, out);
        decoder.decode(std::span(frame.data).first(frame.data.size() / 3), out);
    }
    bool finite = true;
    for (float v : out)
        finite = finite && std::isfinite(v);
    CHECK(finite);
}

}

int main(int argc, char** argv)
{
    std::string const folder = argc > 1 ? argv[1] : "fixtures/media/ogg";
    check_imdct();
    check_vorbis(folder, "vorbis-44k", 2, 44100);
    check_vorbis(folder, "vorbis-22k-mono", 1, 22050);
    check_vorbis(folder, "vorbis-48k-6ch", 6, 48000);
    check_vorbis(folder, "vorbis-ffmpeg", 2, 44100);
    check_opus(folder);
    check_flac(folder);
    check_damage(folder);
    return test::report("vorbis");
}
