// libFuzzer harness for the VP8 decoder: hostile bytes cut into frames by
// two-byte lengths the input itself gives, each decoded and, when shown,
// read back; no crash, no sanitizer finding, and no picture larger than
// the decoder was allowed or of planes other than its size.

#include "media/Vp8.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    using namespace sashfold::media;
    constexpr long long max_pixels = 512 * 512;
    Vp8Decoder decoder(max_pixels);
    std::size_t at = 0;
    while (at + 2 <= size) {
        std::size_t const length = std::min<std::size_t>(size - at - 2, static_cast<std::size_t>(data[at]) << 8 | data[at + 1]);
        std::span<std::uint8_t const> const frame(data + at + 2, length);
        at += 2 + length;
        if (!decoder.decode(frame) || !decoder.shown())
            continue;
        auto const picture = decoder.picture();
        if (!picture)
            continue;
        auto const w = static_cast<std::size_t>(picture->width);
        auto const h = static_cast<std::size_t>(picture->height);
        if (w * h > static_cast<std::size_t>(max_pixels) || picture->luma.size() != w * h
            || picture->chroma.size() != static_cast<std::size_t>(picture->chroma_width()) * 2 * static_cast<std::size_t>(picture->chroma_height()))
            std::abort();
    }
    return 0;
}
