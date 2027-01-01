#include "platform/SharedMemory.h"

#include <new>

// Where a page has no process of its own yet: a block is ordinary memory.

namespace sashfold::platform {

std::shared_ptr<SharedBlock> SharedBlock::make(std::size_t bytes)
{
    if (bytes == 0)
        return nullptr;
    std::shared_ptr<SharedBlock> const block(new SharedBlock);
    block->m_at = new (std::nothrow) std::uint8_t[bytes]();
    if (!block->m_at)
        return nullptr;
    block->m_size = bytes;
    return block;
}

std::shared_ptr<SharedBlock> SharedBlock::take(int, std::size_t)
{
    return nullptr;
}

SharedBlock::~SharedBlock()
{
    delete[] m_at;
}

}
