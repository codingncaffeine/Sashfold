#pragma once

// The File System Standard's storage (https://fs.spec.whatwg.org/): the
// files and folders an origin's scripts keep for themselves, which no reader
// sees among their own. The bindings (src/bindings/FileSystem.cpp) are what a
// script has of it.
//
// One Storage is one origin's (and one container's), shared by every realm of
// that origin and by its workers, which may be on other threads: every member
// may be called on any of them. A KeptStorage is where the files are; a page
// may have one that asks for them instead (ui/FilesDoor.h).

#include "platform/HeldFile.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::fs {

// The names from the origin's root down, UTF-8; empty for the root itself.
using Path = std::vector<std::string>;

enum class Kind : std::uint8_t { None, File, Directory };
enum class Outcome : std::uint8_t { Done, NotFound, WrongKind, NotEmpty, Locked, Full, Failed };

class Storage {
public:
    virtual ~Storage() = default;

    class Open;

    virtual Kind kind(Path const& path) = 0;
    // Makes an empty file or a folder in a folder that is there; Done too
    // where there is one of that kind.
    virtual Outcome create(Path const& path, Kind kind) = 0;
    // What a folder holds, by name; nothing for what is no folder.
    virtual std::optional<std::vector<std::pair<std::string, Kind>>> list(Path const& path) = 0;
    virtual Outcome remove(Path const& path, bool recursive) = 0;

    // A file as it is now: its bytes, or what opens it where it is on the disk.
    struct Snapshot {
        std::uint64_t size = 0;
        double modified = 0; // seconds since the epoch
        std::shared_ptr<platform::FileAtHand const> on_disk;
        std::vector<std::uint8_t> bytes;
    };
    virtual std::optional<Snapshot> snapshot(Path const& path) = 0;

    // Opens a file to change it. `alone`: in place, and nobody else may have
    // it open. Otherwise: a copy (or with `keep` unset an empty file), which
    // takes the file's place when it is committed; several may be at it.
    virtual std::shared_ptr<Open> open(Path const& path, bool alone, bool keep, Outcome& outcome) = 0;

    // How many bytes everything in it comes to.
    virtual std::uint64_t used() = 0;
};

// A file open to be changed, which holds its lock until it goes.
class Storage::Open {
public:
    Open() = default;
    virtual ~Open() = default;
    Open(Open const&) = delete;
    Open& operator=(Open const&) = delete;

    virtual std::uint64_t size() = 0;
    virtual std::size_t read(std::uint64_t at, std::span<std::uint8_t> into) = 0;
    // Past its end the gap is zeros.
    virtual Outcome write(std::uint64_t at, std::span<std::uint8_t const> bytes) = 0;
    virtual Outcome truncate(std::uint64_t size) = 0;
    virtual void flush() = 0;
    // The copy takes the file's place; then, as for abandon, it is over.
    virtual Outcome commit() = 0;
    virtual void abandon() = 0;
    virtual bool over() const = 0;
};

// The files themselves. Each member takes the lock itself. With a folder it
// keeps everything in files there; without one (a private tab) in memory,
// until the last of its users is gone.
class KeptStorage final : public Storage, public std::enable_shared_from_this<KeptStorage> {
public:
    // An empty path: in memory alone.
    explicit KeptStorage(std::filesystem::path directory);

    Kind kind(Path const& path) override;
    Outcome create(Path const& path, Kind kind) override;
    std::optional<std::vector<std::pair<std::string, Kind>>> list(Path const& path) override;
    Outcome remove(Path const& path, bool recursive) override;
    std::optional<Snapshot> snapshot(Path const& path) override;
    std::shared_ptr<Storage::Open> open(Path const& path, bool alone, bool keep, Outcome& outcome) override;

    std::uint64_t used() override;
    // Everything is removed (the reader clears the site's data).
    void clear();
    std::filesystem::path const& directory() const { return m_directory; }

    // The most one origin may keep.
    static constexpr std::uint64_t quota = 10ull << 30;
    static constexpr std::uint64_t memory_quota = 512ull << 20;

private:
    class OpenFile;
    struct Content {
        std::vector<std::uint8_t> bytes;
        double modified = 0;
    };
    struct Node {
        std::shared_ptr<Content> file; // null: a folder
        std::map<std::string, std::unique_ptr<Node>> children;
    };

    std::filesystem::path place(Path const& path) const;
    Node* node(Path const& path);
    Kind kind_locked(Path const& path);
    std::uint64_t count_used();
    bool locked_at_or_under(Path const& path) const;

    std::filesystem::path m_directory;
    std::mutex m_mutex;
    Node m_root;
    std::map<Path, int> m_locks; // how many have a file open; -1 for one that has it alone
    std::uint64_t m_used = 0;
    std::uint64_t m_made = 0;
};

}
