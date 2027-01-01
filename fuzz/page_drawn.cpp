// libFuzzer harness for what a page says it shows (ui/PageDrawn.h): a message
// from a process nobody vouches for, read, and what was read drawn the way
// the window would.

#include "gpu/MadePictures.h"
#include "platform/SharedMemory.h"
#include "ui/PageDrawn.h"

#include <cstddef>
#include <cstdint>

using namespace sashfold;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    // The first byte says how many blocks came beside the message. On the GPU
    // there are a picture, under the number 1, and a video frame's planes,
    // under 2 and 3.
    if (size == 0)
        return 0;
    static std::shared_ptr<platform::SharedBlock> const block = platform::SharedBlock::make(64 * 1024);
    ui::SaidDrawn said;
    said.along.assign(data[0] % 4, block);
    static bool const made = [] {
        gpu::made_pictures()->set_maker(&made, {}, [](gpu::MadePictures::Kind, int width, int height, gpu::SharedPlanes::Plane& into) {
            into = { -1, static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4u, 1, width, height };
            return true;
        });
        static std::shared_ptr<gpu::SharedImage const> const image = gpu::made_pictures()->image({}, 64, 128);
        static std::shared_ptr<gpu::SharedPlanes const> const planes = gpu::made_pictures()->planes({}, 640, 368);
        return image && planes;
    }();
    if (!made)
        return 0;
    // Said in two messages, so that the second can name what the first brought.
    std::size_t const first = (size - 1) / 2;
    ui::PictureReader reader([](std::uint64_t) { });
    for (std::pair<std::size_t, std::size_t> const part : { std::pair(std::size_t { 1 }, size - 1), std::pair(std::size_t { 1 }, first), std::pair(1 + first, size - 1 - first) }) {
        said.bytes.assign(data + part.first, data + part.first + part.second);
        std::optional<ui::PageDrawn> const read = reader.read(said);
        if (!read)
            continue;
        if (read->picture && read->picture->width() <= 512 && read->picture->height() <= 512)
            (void)read->picture->get();
        if (read->scroll) {
            for (auto const& [top, band] : read->scroll->bands) {
                if (band.drawn && band.height() <= 512 && band.drawn->width() <= 512)
                    (void)band.pixels();
            }
        }
        if (read->patches && read->patches->size() <= 16) {
            Bitmap window(64, 64);
            window.set_clip(Rect { 0, 0, 64, 64 });
            ui::put_patches(window, *read->patches, 3, 5);
        }
    }
    return 0;
}
