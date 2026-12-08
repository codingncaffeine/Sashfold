// The WebM project's VP9 and VP8 test vectors (vp80-*), decoded and
// compared frame by frame
// with the MD5 of each frame the reference decoder shows. The vectors are
// fetched by tools/vp9-conformance-fetch.sh (a fresh clone has none); the
// list names the ones held exact, one a line.
//
//   vp9_conformance <folder> <streams.txt> [--api software|playback] [--only NAME] [--threads N] [--verbose 1]
//
// playback decodes as <video> does: the best decoder there is, with its
// fallbacks (media/FrameDecoder.h). `vp9_conformance --bench FILE
// [threads] [rounds]` times the software decoder on a file instead.
//
// A vector is a WebM or IVF file; each block may be a superframe, and shows
// the last picture it shows (a superframe of spatial layers shows its top
// layer), as the reference decoder outputs one picture a block. The MD5
// of a frame is over its planes' samples row by row, a byte each at 8 bits
// and a little-endian 16-bit word deeper, the chroma planes at their
// sampling's size: as the reference decoder's --md5 writes it.

#include "crypto/Md5.h"
#include "media/FrameDecoder.h"
#include "media/Vp8.h"
#include "media/Vp9.h"
#include "media/Vp9Software.h"
#include "media/WebM.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace sashfold;
using Bytes = std::vector<std::uint8_t>;

Bytes read_file(std::filesystem::path const& path)
{
    std::ifstream in(path, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(in)), {});
}

// The coded blocks of an IVF or WebM file, in order.
std::optional<std::vector<Bytes>> blocks_of(Bytes const& file)
{
    std::vector<Bytes> blocks;
    if (file.size() >= 32 && std::memcmp(file.data(), "DKIF", 4) == 0) {
        std::size_t at = static_cast<std::size_t>(file[6]) | (static_cast<std::size_t>(file[7]) << 8);
        while (at + 12 <= file.size()) {
            std::size_t const size = static_cast<std::size_t>(file[at]) | (static_cast<std::size_t>(file[at + 1]) << 8)
                | (static_cast<std::size_t>(file[at + 2]) << 16) | (static_cast<std::size_t>(file[at + 3]) << 24);
            at += 12;
            if (size > file.size() - at)
                return std::nullopt;
            blocks.emplace_back(file.begin() + static_cast<std::ptrdiff_t>(at), file.begin() + static_cast<std::ptrdiff_t>(at + size));
            at += size;
        }
        return blocks;
    }
    media::WebmParser parser;
    if (!parser.append(file))
        return std::nullopt;
    std::uint64_t video = 0;
    for (media::WebmTrack const& track : parser.init().tracks) {
        if (track.codec_id == "V_VP9" || track.codec_id == "V_VP8")
            video = track.number;
    }
    for (media::WebmFrame& frame : parser.take_frames()) {
        if (frame.track == video)
            blocks.push_back(std::move(frame.data));
    }
    return blocks;
}

std::string md5_of(media::Nv12Picture const& picture)
{
    crypto::Md5 md5;
    if (!picture.planar) {
        md5.update(picture.luma);
        int const cw = picture.chroma_width();
        int const ch = picture.chroma_height();
        Bytes plane(static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch));
        for (int c = 0; c < 2; ++c) {
            for (std::size_t i = 0; i < plane.size(); ++i)
                plane[i] = picture.chroma[2 * i + static_cast<std::size_t>(c)];
            md5.update(plane);
        }
    } else {
        media::Nv12Picture::Planar const& p = *picture.planar;
        auto const add = [&](std::vector<std::uint16_t> const& samples) {
            Bytes bytes;
            if (p.bit_depth_luma > 8) {
                bytes.resize(samples.size() * 2);
                for (std::size_t i = 0; i < samples.size(); ++i) {
                    bytes[2 * i] = static_cast<std::uint8_t>(samples[i]);
                    bytes[2 * i + 1] = static_cast<std::uint8_t>(samples[i] >> 8);
                }
            } else {
                bytes.assign(samples.begin(), samples.end());
            }
            md5.update(bytes);
        };
        add(p.y);
        add(p.cb);
        add(p.cr);
    }
    auto const digest = md5.finish();
    std::string hex;
    char buf[3];
    for (std::uint8_t b : digest) {
        std::snprintf(buf, sizeof buf, "%02x", b);
        hex += buf;
    }
    return hex;
}

struct Outcome {
    bool pass = false;
    std::size_t frames = 0;
    std::size_t expected = 0;
    std::string why;
};

bool g_verbose = false;

Outcome run(std::filesystem::path const& folder, std::string const& name, bool playback, int threads)
{
    Outcome outcome;
    std::vector<std::string> expected;
    {
        std::ifstream md5s(folder / (name + ".md5"));
        std::string line;
        while (std::getline(md5s, line)) {
            std::istringstream words(line);
            std::string sum;
            if (words >> sum)
                expected.push_back(sum);
        }
    }
    outcome.expected = expected.size();
    Bytes const file = read_file(folder / name);
    if (file.empty() || expected.empty()) {
        outcome.why = "missing file or md5";
        return outcome;
    }
    auto const blocks = blocks_of(file);
    if (!blocks) {
        outcome.why = "container unreadable";
        return outcome;
    }

    auto check = [&](media::Nv12Picture const& picture) {
        std::size_t const index = outcome.frames++;
        if (index >= expected.size()) {
            if (outcome.why.empty())
                outcome.why = "more frames than expected";
            return;
        }
        if (md5_of(picture) != expected[index] && outcome.why.empty())
            outcome.why = "frame " + std::to_string(index + 1) + " differs";
    };

    bool const vp8 = name.starts_with("vp80-");
    if (vp8 && !playback) {
        media::Vp8Decoder decoder;
        for (Bytes const& block : *blocks) {
            if (!decoder.decode(block)) {
                if (outcome.why.empty())
                    outcome.why = "decode failed after frame " + std::to_string(outcome.frames);
                continue;
            }
            if (decoder.shown()) {
                if (auto picture = decoder.picture())
                    check(*picture);
            }
        }
    } else if (playback) {
        std::string error;
        auto decoder = media::open_frame_decoder(vp8 ? "V_VP8" : "V_VP9", {}, error);
        if (!decoder) {
            outcome.why = error;
            return outcome;
        }
        for (Bytes const& block : *blocks) {
            auto result = decoder->decode(block, true);
            if (result.shown)
                check(*result.shown);
        }
    } else {
        auto decoder = media::open_software_vp9(media::vp9_max_frame_pixels, threads);
        media::Vp9HeaderReader reader;
        for (Bytes const& block : *blocks) {
            // A block shows one picture, its last (a spatial layer's
            // superframe holds a frame for each layer).
            std::optional<media::Nv12Picture> shown;
            for (auto const frame : media::split_vp9_superframe(block)) {
                auto const header = reader.read(frame);
                if (g_verbose && header) {
                    std::printf("  %zu bytes: %s%dx%d show %d existing %d intra_only %d refs %d %d %d refresh %02x filter %d err %d ctx %d reset %d\n",
                        frame.size(), header->key_frame ? "key " : "", header->width, header->height, header->show_frame, header->show_existing_frame,
                        header->intra_only, header->ref_frame_idx[0], header->ref_frame_idx[1], header->ref_frame_idx[2], header->refresh_frame_flags,
                        header->interp_filter, header->error_resilient, header->frame_context_idx, header->reset_frame_context);
                }
                if (!header) {
                    if (outcome.why.empty())
                        outcome.why = "header unreadable at frame " + std::to_string(outcome.frames + 1);
                    continue;
                }
                if (header->show_existing_frame) {
                    shown = decoder->read_slot(header->frame_to_show);
                    continue;
                }
                if (!decoder->decode(frame, *header)) {
                    if (outcome.why.empty())
                        outcome.why = "decode failed after frame " + std::to_string(outcome.frames);
                    continue;
                }
                if (header->show_frame)
                    shown = decoder->read_last();
            }
            if (shown)
                check(*shown);
        }
    }
    if (outcome.why.empty() && outcome.frames != expected.size())
        outcome.why = std::to_string(outcome.frames) + " frames of " + std::to_string(expected.size());
    outcome.pass = outcome.why.empty();
    return outcome;
}

}

// Decodes a file `rounds` times through the software decoder and prints
// the frames a second.
int bench(std::filesystem::path const& path, int threads, int rounds)
{
    Bytes const file = read_file(path);
    auto const blocks = blocks_of(file);
    if (!blocks)
        return 2;
    std::size_t frames = 0;
    auto const t0 = std::chrono::steady_clock::now();
    for (int round = 0; round < rounds; ++round) {
        auto decoder = media::open_software_vp9(media::vp9_max_frame_pixels, threads);
        media::Vp9HeaderReader reader;
        for (Bytes const& block : *blocks) {
            for (auto const frame : media::split_vp9_superframe(block)) {
                auto const header = reader.read(frame);
                if (!header || header->show_existing_frame)
                    continue;
                if (!decoder->decode(frame, *header))
                    return 1;
                frames++;
            }
        }
    }
    double const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%zu frames in %.2f s: %.1f fps\n", frames, seconds, static_cast<double>(frames) / seconds);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc >= 3 && std::string(argv[1]) == "--bench")
        return bench(argv[2], argc >= 4 ? std::atoi(argv[3]) : 0, argc >= 5 ? std::atoi(argv[4]) : 1);
    if (argc < 3) {
        std::fprintf(stderr, "usage: vp9_conformance <folder> <streams.txt> [--api software|playback] [--only NAME] [--threads N] [--verbose 1]\n");
        return 2;
    }
    std::filesystem::path const folder = argv[1];
    bool playback = false;
    std::string only;
    int threads = 0;
    for (int i = 3; i + 1 < argc; i += 2) {
        std::string const flag = argv[i];
        if (flag == "--api")
            playback = std::string(argv[i + 1]) == "playback";
        else if (flag == "--only")
            only = argv[i + 1];
        else if (flag == "--threads")
            threads = std::atoi(argv[i + 1]);
        else if (flag == "--verbose")
            g_verbose = std::string(argv[i + 1]) == "1";
    }
    std::vector<std::string> names;
    {
        std::ifstream list(argv[2]);
        std::string line;
        while (std::getline(list, line)) {
            if (line.empty() || line[0] == '#')
                continue;
            if (!only.empty() && line.find(only) == std::string::npos)
                continue;
            names.push_back(line);
        }
    }
    int passed = 0;
    int failed = 0;
    auto const started = std::chrono::steady_clock::now();
    for (std::string const& name : names) {
        auto const t0 = std::chrono::steady_clock::now();
        Outcome const outcome = run(folder, name, playback, threads);
        double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (outcome.pass) {
            ++passed;
            std::printf("PASS %s (%zu frames, %.0f ms)\n", name.c_str(), outcome.frames, ms);
        } else {
            ++failed;
            std::printf("FAIL %s: %s\n", name.c_str(), outcome.why.c_str());
        }
        std::fflush(stdout);
    }
    double const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::printf("%d of %d vectors exact (%.1f s)\n", passed, passed + failed, seconds);
    return failed == 0 ? 0 : 1;
}
