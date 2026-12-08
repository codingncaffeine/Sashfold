// libFuzzer harness for the software VP9 decoder: hostile bytes cut into
// blocks by two-byte lengths the input itself gives, each block split into
// its superframe's frames, every header read and every frame decoded, the
// shown pictures read back; no crash, no sanitizer finding, and no picture
// larger than the decoder was allowed or of planes other than its size.

#include "media/Vp9.h"
#include "media/Vp9Software.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>

namespace {

// 512 x 512 samples, or any shape of that area: room for every tool, and
// ten pictures of it stay well inside the fuzzer's memory.
constexpr long long max_pixels = 512 * 512;

void check(std::optional<sashfold::media::Nv12Picture> const& picture)
{
    if (!picture)
        return;
    auto const w = static_cast<std::size_t>(picture->width);
    auto const h = static_cast<std::size_t>(picture->height);
    if (w * h > static_cast<std::size_t>(max_pixels))
        std::abort();
    if (picture->planar) {
        if (picture->planar->y.size() != w * h)
            std::abort();
    } else if (picture->luma.size() != w * h
        || picture->chroma.size() != static_cast<std::size_t>(picture->chroma_width()) * 2 * static_cast<std::size_t>(picture->chroma_height())) {
        std::abort();
    }
}

}

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    using namespace sashfold::media;
    auto decoder = open_software_vp9(max_pixels, 1);
    Vp9HeaderReader reader;
    std::size_t at = 0;
    while (at + 2 <= size) {
        std::size_t const length = std::min<std::size_t>(size - at - 2, static_cast<std::size_t>(data[at]) << 8 | data[at + 1]);
        std::span<std::uint8_t const> const block(data + at + 2, length);
        at += 2 + length;
        for (auto const frame : split_vp9_superframe(block)) {
            std::optional<Vp9FrameHeader> const header = reader.read(frame);
            if (!header)
                continue;
            if (header->show_existing_frame) {
                check(decoder->read_slot(header->frame_to_show));
                continue;
            }
            if (decoder->decode(frame, *header) && header->show_frame)
                check(decoder->read_last());
        }
    }
    return 0;
}
