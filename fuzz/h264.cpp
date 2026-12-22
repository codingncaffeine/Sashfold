// libFuzzer harness for the software H.264 decoder: hostile bytes read as
// an Annex B stream (parameter sets, slices, anything) and decoded whole,
// then in access units whose lengths the input itself chooses, through the
// host's buffer bookkeeping (media/H264Decoder.h); no crash, no sanitizer
// finding, and no picture larger than the decoder was allowed.

#include "media/H264Decoder.h"
#include "media/H264Software.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>

namespace {

// 4096 macroblocks (1024 x 1024 samples, or any shape of that area):
// room for every tool, and seventeen slots of it stay well inside the
// fuzzer's memory.
constexpr int max_macroblocks = 64 * 64;

// A picture within the allowed area, its planes the sizes it says: two
// planes of bytes for 8 bits 4:2:0, and for every other depth and chroma
// format three planes of their own shape, the two byte planes left empty.
void check(std::optional<sashfold::media::Nv12Picture> const& picture)
{
    if (!picture)
        return;
    if (picture->width <= 0 || picture->height <= 0)
        std::abort();
    std::size_t const w = static_cast<std::size_t>(picture->width), h = static_cast<std::size_t>(picture->height);
    if (w * h > static_cast<std::size_t>(max_macroblocks) * 256)
        std::abort();
    if (!picture->planar) {
        if (picture->luma.size() != w * h
            || picture->chroma.size() != static_cast<std::size_t>(picture->chroma_width()) * 2 * static_cast<std::size_t>(picture->chroma_height()))
            std::abort();
        return;
    }
    sashfold::media::Nv12Picture::Planar const& planar = *picture->planar;
    int const format = planar.chroma_format;
    if (format < 0 || format > 3 || planar.bit_depth_luma < 8 || planar.bit_depth_luma > 14 || planar.bit_depth_chroma < 8 || planar.bit_depth_chroma > 14)
        std::abort();
    // 4:2:0 and 4:2:2 halve the width, 4:2:0 the height too (rounded up);
    // 4:0:0 has no chroma at all.
    int const chroma_width = format == 0 ? 0 : (format == 3 ? picture->width : (picture->width + 1) / 2);
    int const chroma_height = format == 0 ? 0 : (format == 1 ? (picture->height + 1) / 2 : picture->height);
    std::size_t const chroma = static_cast<std::size_t>(chroma_width) * static_cast<std::size_t>(chroma_height);
    if (planar.chroma_width != chroma_width || planar.chroma_height != chroma_height || !picture->luma.empty() || !picture->chroma.empty()
        || planar.y.size() != w * h || planar.cb.size() != chroma || planar.cr.size() != chroma)
        std::abort();
}

}

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    using namespace sashfold::media;
    {
        H264Decoder whole(open_software_h264(max_macroblocks));
        check(whole.decode(std::span<std::uint8_t const>(data, size)));
    }
    H264Decoder pieces(open_software_h264(max_macroblocks));
    std::size_t at = 0;
    while (at < size) {
        std::size_t const length = std::min<std::size_t>(size - at, 1 + data[at] * 7 % 997);
        check(pieces.decode(std::span<std::uint8_t const>(data + at, length)));
        at += length;
    }
    pieces.reset();
    check(pieces.decode(std::span<std::uint8_t const>(data, size / 2)));
    return 0;
}
