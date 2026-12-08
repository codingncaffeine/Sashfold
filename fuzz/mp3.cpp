// libFuzzer harness for the MP3 stream parser and decoder: hostile bytes
// fed whole and then in pieces whose lengths the input itself chooses,
// every frame found decoded; no crash, no sanitizer finding, no frame
// larger than the input, and nothing but finite samples out.

#include "media/Mp3.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    using namespace sashfold::media;
    Mp3Decoder decoder;
    std::vector<float> out;
    auto decode_all = [&](MpegAudioParser& parser) {
        for (auto const& frame : parser.take_frames()) {
            if (frame.data.size() > size)
                std::abort();
            out.clear();
            (void)decoder.decode(frame.data, out);
            for (float v : out)
                if (!std::isfinite(v))
                    std::abort();
        }
    };
    {
        MpegAudioParser whole;
        (void)whole.append(std::span<std::uint8_t const>(data, size));
        decode_all(whole);
    }
    // The bytes as a frame by themselves, header and all.
    out.clear();
    (void)decoder.decode(std::span<std::uint8_t const>(data, size), out);
    MpegAudioParser pieces;
    std::size_t at = 0;
    while (at < size) {
        std::size_t const length = std::min<std::size_t>(size - at, 1 + data[at] % 61);
        if (!pieces.append(std::span<std::uint8_t const>(data + at, length)))
            break;
        decode_all(pieces);
        at += length;
    }
    pieces.reset();
    (void)pieces.append(std::span<std::uint8_t const>(data, size / 2));
    return 0;
}
