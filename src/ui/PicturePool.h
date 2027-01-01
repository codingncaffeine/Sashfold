#pragma once

// The memory a page paints its pictures in: blocks the window can see too
// (platform/SharedMemory.h), used again and again. Filling a new block costs
// some fifteen times what filling a used one does, since the system makes
// every page of it on the way; so the block of a picture nobody holds any
// more is kept for the next of its size.
//
// A block comes back when the last Bitmap on it goes. Whoever gives a picture
// to the window holds it until the window has let it go, and so no block is
// painted in while the window may still draw it.

#include "core/Bitmap.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>

namespace sashfold::platform {
class SharedBlock; // platform/SharedMemory.h
}

namespace sashfold::ui {

// A picture of no more bytes than this is said with its bytes, and has no
// block: a caret, a scroll bar's thumb.
inline constexpr std::size_t small_picture_bytes = 16u * 1024u;

// A block while a picture lies in it.
class LentBlock : public PixelBlock {
public:
    std::shared_ptr<platform::SharedBlock> const& shared() const { return m_block; }
    std::span<std::uint8_t> bytes() override;

protected:
    explicit LentBlock(std::shared_ptr<platform::SharedBlock> block)
        : m_block(std::move(block))
    {
    }
    std::shared_ptr<platform::SharedBlock> m_block;
};

class PicturePool {
public:
    PicturePool();
    ~PicturePool();
    PicturePool(PicturePool const&) = delete;
    PicturePool& operator=(PicturePool const&) = delete;

    // A picture of that size to paint in, filled with `fill`; in ordinary
    // memory when there is no block to be had.
    std::shared_ptr<Bitmap> picture(int width, int height, Color fill);
    // The same with whatever is in its memory: for a painter that writes
    // every pixel.
    std::shared_ptr<Bitmap> unpainted(int width, int height);
    // A block alone, for what is no Bitmap (a video's frame as it was
    // decoded); null for so few bytes that they are said themselves, and
    // when there is none to be had.
    std::shared_ptr<LentBlock> block(std::size_t bytes);
    // The blocks nobody paints in now are given back to the system, and those
    // that come back before the next picture is painted: a page that is no
    // longer shown.
    void let_go();

    struct Counts {
        std::uint64_t made = 0; // blocks asked of the system
        std::uint64_t again = 0; // pictures painted in a block used before
        std::size_t idle_bytes = 0; // in blocks nobody paints in now
    };
    Counts counts() const;

private:
    struct Shelf;
    class Lent;
    std::shared_ptr<Shelf> m_shelf; // the blocks lent hold it too: one may come back after the pool is gone
};

}
