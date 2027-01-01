// libFuzzer harness for what a page says it shows (ui/PageDrawn.h): a message
// from a process nobody vouches for, read, and what was read drawn the way
// the window would.

#include "platform/SharedMemory.h"
#include "ui/PageDrawn.h"

#include <cstddef>
#include <cstdint>

using namespace sashfold;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    // The first byte says how many blocks came beside the message.
    if (size == 0)
        return 0;
    static std::shared_ptr<platform::SharedBlock> const block = platform::SharedBlock::make(64 * 1024);
    ui::SaidDrawn said;
    said.along.assign(data[0] % 4, block);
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
        if (read->patches && read->patches->size() <= 16) {
            Bitmap window(64, 64);
            window.set_clip(Rect { 0, 0, 64, 64 });
            ui::put_patches(window, *read->patches, 3, 5);
        }
    }
    return 0;
}
