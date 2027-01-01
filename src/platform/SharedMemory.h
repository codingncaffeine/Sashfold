#pragma once

// A block of memory two processes can both see: a page paints its pictures in
// one and the window draws them from it, with nothing copied on the way. The
// one that made it hands over its descriptor; the other takes the block by it.
//
// Linux has them. Elsewhere, until a page has a process of its own there, a
// block is ordinary memory with no descriptor.

#include "core/Bitmap.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace sashfold::platform {

class SharedBlock final : public PixelBlock {
public:
    // Zeroed memory, `bytes` of it or a little more. Null when the system
    // refuses it.
    static std::shared_ptr<SharedBlock> make(std::size_t bytes);
    // The block behind a descriptor another process sent, to be read and not
    // written. The descriptor is this call's to close, whatever comes of it.
    // Null for anything that is not a block of `bytes` or more which nobody
    // can make smaller: reading past the end of one that shrank would end
    // this process.
    static std::shared_ptr<SharedBlock> take(int descriptor, std::size_t bytes);
    ~SharedBlock() override;

    std::span<std::uint8_t> bytes() override { return { m_at, m_size }; }
    // What to send for the other process to take it by; -1 where there is none.
    int descriptor() const { return m_descriptor; }

private:
    SharedBlock() = default;
    std::uint8_t* m_at = nullptr;
    std::size_t m_size = 0;
    int m_descriptor = -1;
};

}
