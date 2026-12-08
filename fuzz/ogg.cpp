// libFuzzer harness for the Ogg parser and the Vorbis decoder: hostile
// bytes fed whole and in pieces the input sizes; a stream whose headers
// set a decoder up has every packet decoded. No crash, no sanitizer
// finding, no packet larger than the input, only finite samples.

#include "media/Ogg.h"
#include "media/Vorbis.h"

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
    for (std::size_t piece : { size, std::size_t(0) }) {
        OggParser parser;
        std::vector<WebmFrame> frames;
        if (piece != 0) {
            (void)parser.append(std::span<std::uint8_t const>(data, size));
            frames = parser.take_frames();
        } else {
            std::size_t at = 0;
            while (at < size) {
                std::size_t const length = std::min<std::size_t>(size - at, 1 + data[at] % 97);
                if (!parser.append(std::span<std::uint8_t const>(data + at, length)))
                    break;
                for (WebmFrame& f : parser.take_frames())
                    frames.push_back(std::move(f));
                at += length;
            }
        }
        for (WebmFrame const& f : frames)
            if (f.data.size() > size)
                std::abort();
        if (!parser.has_init() || parser.track().codec_id != "A_VORBIS")
            continue;
        auto const headers = split_xiph_laced(parser.track().codec_private);
        if (!headers || headers->size() != 3)
            continue;
        VorbisDecoder decoder;
        bool ok = true;
        for (auto const& h : *headers)
            ok = ok && decoder.header(h);
        if (!ok)
            continue;
        std::vector<float> out;
        for (WebmFrame const& f : frames) {
            out.clear();
            (void)decoder.decode(f.data, out);
            for (float v : out)
                if (!std::isfinite(v))
                    std::abort();
        }
    }
    return 0;
}
