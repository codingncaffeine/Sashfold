#include "ui/PicturePool.h"

#include "platform/SharedMemory.h"

#include <algorithm>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace sashfold::ui {

std::span<std::uint8_t> LentBlock::bytes() { return m_block->bytes(); }

struct PicturePool::Shelf {
    // What is kept for later: enough for a large window's pictures to be
    // painted again in, and no more.
    static constexpr std::size_t most_idle = 48u * 1024u * 1024u;

    std::mutex mutex;
    std::vector<std::shared_ptr<platform::SharedBlock>> idle; // the one used last at the end
    Counts counts;
    // Nothing is painted now (the page is hidden, or the pool is gone): what
    // comes back is let go too, until something is painted again.
    bool resting = false;

    std::shared_ptr<platform::SharedBlock> block(std::size_t bytes)
    {
        {
            std::lock_guard const lock(mutex);
            resting = false;
            // The one used last that is large enough and not wastefully so.
            for (std::size_t i = idle.size(); i-- > 0;) {
                std::size_t const size = idle[i]->bytes().size();
                if (size < bytes || size > bytes + bytes / 4 + 4096)
                    continue;
                std::shared_ptr<platform::SharedBlock> found = std::move(idle[i]);
                idle.erase(idle.begin() + static_cast<std::ptrdiff_t>(i));
                counts.idle_bytes -= size;
                ++counts.again;
                return found;
            }
            ++counts.made;
        }
        return platform::SharedBlock::make(bytes);
    }

    void back(std::shared_ptr<platform::SharedBlock> block)
    {
        std::vector<std::shared_ptr<platform::SharedBlock>> gone; // freed past the lock
        std::lock_guard const lock(mutex);
        if (resting) {
            gone.push_back(std::move(block));
            return;
        }
        counts.idle_bytes += block->bytes().size();
        idle.push_back(std::move(block));
        while (counts.idle_bytes > most_idle) {
            counts.idle_bytes -= idle.front()->bytes().size();
            gone.push_back(std::move(idle.front()));
            idle.erase(idle.begin());
        }
    }
};

// Gives its block back to the shelf when the picture goes.
class PicturePool::Lent final : public LentBlock {
public:
    Lent(std::shared_ptr<Shelf> shelf, std::shared_ptr<platform::SharedBlock> block)
        : LentBlock(std::move(block))
        , m_shelf(std::move(shelf))
    {
    }
    ~Lent() override { m_shelf->back(std::move(m_block)); }

private:
    std::shared_ptr<Shelf> m_shelf;
};

PicturePool::PicturePool()
    : m_shelf(std::make_shared<Shelf>())
{
}

PicturePool::~PicturePool()
{
    let_go();
}

std::shared_ptr<Bitmap> PicturePool::unpainted(int width, int height)
{
    std::size_t const bytes = static_cast<std::size_t>(std::max(width, 0)) * static_cast<std::size_t>(std::max(height, 0)) * 4u;
    return std::make_shared<Bitmap>(width, height, std::shared_ptr<PixelBlock>(block(bytes)));
}

std::shared_ptr<LentBlock> PicturePool::block(std::size_t bytes)
{
    // (A picture this small is said with its bytes: ui/PageDrawn.h.)
    if (bytes <= small_picture_bytes)
        return nullptr;
    std::shared_ptr<platform::SharedBlock> block = m_shelf->block(bytes);
    return block ? std::make_shared<Lent>(m_shelf, std::move(block)) : nullptr;
}

std::shared_ptr<Bitmap> PicturePool::picture(int width, int height, Color fill)
{
    std::shared_ptr<Bitmap> made = unpainted(width, height);
    std::span<std::uint8_t> const pixels = made->writable_pixels();
    for (std::size_t at = 0; at + 3 < pixels.size(); at += 4) {
        pixels[at] = fill.r;
        pixels[at + 1] = fill.g;
        pixels[at + 2] = fill.b;
        pixels[at + 3] = fill.a;
    }
    return made;
}

void PicturePool::let_go()
{
    std::vector<std::shared_ptr<platform::SharedBlock>> gone;
    std::lock_guard const lock(m_shelf->mutex);
    gone.swap(m_shelf->idle);
    m_shelf->resting = true;
    m_shelf->counts.idle_bytes = 0;
}

PicturePool::Counts PicturePool::counts() const
{
    std::lock_guard const lock(m_shelf->mutex);
    return m_shelf->counts;
}

}
