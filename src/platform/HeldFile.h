#pragma once

// Files that are open to be read, and files that can be opened when somebody
// wants to. The window knows where the reader's files and a site's stored ones
// are; a page knows only that it may have them opened (ui/ChosenFiles.h), and
// reads what was opened for it.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace sashfold::platform {

// Open, and read at any place, from any thread. Where there are descriptors,
// one can be sent to another process, which takes the file by it (adopt).
class HeldFile {
public:
    // Null for what cannot be opened, or is no ordinary file.
    static std::shared_ptr<HeldFile> open(std::filesystem::path const& path);
    // The file behind a descriptor another process sent, which is this call's
    // to close, whatever comes of it. Null where it is no ordinary file, or
    // there are no descriptors.
    static std::shared_ptr<HeldFile> adopt(int descriptor);
    ~HeldFile();
    HeldFile(HeldFile const&) = delete;
    HeldFile& operator=(HeldFile const&) = delete;

    // As it was when it was opened here.
    std::uint64_t size() const { return m_size; }
    // Up to `count` bytes from `offset`; how many there were.
    std::size_t read(std::uint64_t offset, std::uint8_t* into, std::size_t count) const;
    // What to send for the other process to adopt; -1 where there is none.
    int descriptor() const;

private:
    HeldFile() = default;
    std::intptr_t m_file = -1;
    std::uint64_t m_size = 0;
};

// A file somebody was given, as it was at that moment (File API §4: a
// snapshot), to be opened when it is first read. Safe from any thread.
class FileAtHand {
public:
    struct Opening {
        std::shared_ptr<HeldFile> file; // null where it cannot be had
        bool gone = false; // and there is none in its place
    };
    virtual ~FileAtHand() = default;
    enum class As : std::uint8_t {
        ItWas, // only while it is still as it was then
        ItIsNow,
    };
    virtual Opening open(As as) const = 0;
    // Where it is; empty to a page, which is not told.
    virtual std::string path() const { return {}; }
};

}
