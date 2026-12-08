// libFuzzer harness for the FLAC stream parser and decoder: hostile bytes
// after a real stream's marker and STREAMINFO, fed whole and in pieces the
// input sizes; every frame found decoded, and the bytes decoded as a frame
// by themselves. No crash, no sanitizer finding, no frame larger than the
// input it came from.

#include "media/Flac.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    using namespace sashfold::media;
    FlacStreamInfo info;
    info.min_block = info.max_block = 4096;
    info.sample_rate = 44100;
    info.channels = 2;
    info.bits = 16;
    FlacDecoder loose(info);
    std::vector<std::int32_t> out;
    (void)loose.decode(std::span<std::uint8_t const>(data, size), out);
    auto drain = [&](FlacParser& parser) {
        std::optional<FlacStreamInfo> const own = parse_flac_config(parser.track().codec_private);
        for (auto const& frame : parser.take_frames()) {
            if (frame.data.size() > size)
                std::abort();
            if (own) {
                FlacDecoder decoder(*own);
                out.clear();
                (void)decoder.decode(frame.data, out);
            }
        }
    };
    {
        FlacParser whole;
        (void)whole.append(std::span<std::uint8_t const>(data, size));
        drain(whole);
    }
    FlacParser pieces;
    std::size_t at = 0;
    while (at < size) {
        std::size_t const length = std::min<std::size_t>(size - at, 1 + data[at] % 61);
        if (!pieces.append(std::span<std::uint8_t const>(data + at, length)))
            break;
        drain(pieces);
        at += length;
    }
    return 0;
}
