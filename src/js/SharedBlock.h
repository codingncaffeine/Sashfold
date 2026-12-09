#pragma once

// A SharedArrayBuffer's bytes (§25.2): one block that every agent sharing
// the buffer holds a reference to, each heap with its own buffer object
// over it. Its whole maximum is reserved at once, so growing never moves it
// while another thread reads; its length only grows.

#include "platform/Memory.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

namespace sashfold::js {

class SharedBlock {
public:
    // Null when the system refuses the memory.
    static std::shared_ptr<SharedBlock> make(std::size_t length, std::optional<std::size_t> max)
    {
        std::size_t const most = max.value_or(length);
        std::size_t const reserved = round(std::max<std::size_t>(most, 1));
        void* const base = platform::reserve_address_space(reserved);
        if (base == nullptr)
            return nullptr;
        auto block = std::shared_ptr<SharedBlock>(new SharedBlock(static_cast<std::uint8_t*>(base), reserved, max));
        if (!block->commit(length))
            return nullptr;
        block->m_length.store(length);
        return block;
    }
    ~SharedBlock() { platform::release_address_space(m_base, m_reserved); }
    SharedBlock(SharedBlock const&) = delete;
    SharedBlock& operator=(SharedBlock const&) = delete;

    std::uint8_t* data() const { return m_base; }
    std::size_t length() const { return m_length.load(std::memory_order_seq_cst); }
    std::optional<std::size_t> max() const { return m_max; }
    // HostGrowSharedArrayBuffer: never shrinks; false when past the maximum
    // or the system refuses.
    bool grow(std::size_t length)
    {
        std::lock_guard const held(m_grow);
        if (!m_max || length > *m_max)
            return false;
        if (length <= m_length.load())
            return length == m_length.load();
        if (!commit(length))
            return false;
        m_length.store(length);
        return true;
    }

    // Grows from exactly `from` bytes (a WebAssembly memory.grow, which
    // returns the old size): false when another agent grew it first or the
    // growth is refused.
    bool grow_from(std::size_t from, std::size_t length)
    {
        std::lock_guard const held(m_grow);
        if (m_length.load() != from || !m_max || length > *m_max)
            return false;
        if (!commit(length))
            return false;
        m_length.store(length);
        return true;
    }

private:
    SharedBlock(std::uint8_t* base, std::size_t reserved, std::optional<std::size_t> max)
        : m_base(base)
        , m_reserved(reserved)
        , m_max(max)
    {
    }
    static std::size_t round(std::size_t n) { return (n + 65535) / 65536 * 65536; }
    bool commit(std::size_t length)
    {
        std::size_t const want = round(length);
        if (want <= m_committed)
            return true;
        if (!platform::commit_pages(m_base + m_committed, want - m_committed))
            return false;
        m_committed = want;
        return true;
    }

    std::uint8_t* m_base;
    std::size_t m_reserved;
    std::size_t m_committed = 0;
    std::optional<std::size_t> m_max;
    std::atomic<std::size_t> m_length { 0 };
    std::mutex m_grow;
};

} // namespace sashfold::js
