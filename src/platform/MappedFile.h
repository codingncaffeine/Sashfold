#pragma once

// A file's bytes as the system keeps them: mapped to read, and not read into
// memory of the program's own. What is looked at is brought in, what is not
// costs nothing, every process that maps the same file shares the same pages,
// and the system may drop them when memory is short: they are still on disk.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace sashfold::platform {

class MappedFile {
public:
    // Null for what cannot be opened or mapped, is no ordinary file, is empty
    // or holds more than `most`.
    static std::shared_ptr<MappedFile const> open(std::filesystem::path const& path, std::uintmax_t most);
    ~MappedFile();
    MappedFile(MappedFile const&) = delete;
    MappedFile& operator=(MappedFile const&) = delete;

    std::uint8_t const* data() const { return m_data; }
    std::size_t size() const { return m_size; }

private:
    MappedFile() = default;
    std::uint8_t const* m_data = nullptr;
    std::size_t m_size = 0;
    [[maybe_unused]] void* m_handle = nullptr; // Windows: the mapping
};

}
