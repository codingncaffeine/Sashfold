#pragma once

// A font file's bytes, which a face reads its tables from for as long as it
// lives: the bytes of a font that came over the network, or a font file of
// the system's mapped to read (platform/MappedFile.h), so that a face costs
// the pages it has looked at and every process shares them. Never changed
// once made; a copy shares them.

#include "platform/MappedFile.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace sashfold::text {

class FontBytes {
public:
    FontBytes() = default;
    FontBytes(std::vector<std::uint8_t> own)
        : m_own(std::make_shared<std::vector<std::uint8_t> const>(std::move(own)))
        , m_data(m_own->data())
        , m_size(m_own->size())
    {
    }
    explicit FontBytes(std::shared_ptr<platform::MappedFile const> mapped)
        : m_mapped(std::move(mapped))
        , m_data(m_mapped ? m_mapped->data() : nullptr)
        , m_size(m_mapped ? m_mapped->size() : 0)
    {
    }

    std::size_t size() const { return m_size; }
    bool empty() const { return m_size == 0; }
    std::uint8_t const* data() const { return m_data; }
    std::uint8_t operator[](std::size_t at) const { return m_data[at]; }
    std::uint8_t const* begin() const { return m_data; }
    std::uint8_t const* end() const { return m_data + m_size; }
    operator std::span<std::uint8_t const>() const { return { m_data, m_size }; }

private:
    std::shared_ptr<std::vector<std::uint8_t> const> m_own;
    std::shared_ptr<platform::MappedFile const> m_mapped;
    std::uint8_t const* m_data = nullptr;
    std::size_t m_size = 0;
};

}
