#pragma once

// The File System Standard's storage (https://fs.spec.whatwg.org/): the
// files and folders an origin's scripts keep for themselves, which no reader
// sees among their own. The bindings (src/bindings/FileSystem.cpp) are what a
// script has of it.
//
// One Storage is one origin's (and one container's), shared by every realm of
// that origin and by its workers, which may be on other threads: each member
// takes its lock itself. With a folder it keeps everything in files there;
// without one (a private tab) in memory, until the last of its users is gone.

#include <cstdint>
#include <filesystem>
#include <fstream>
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

class Storage : public std::enable_shared_from_this<Storage> {
public:
    // An empty path: in memory alone.
    explicit Storage(std::filesystem::path directory);

    class Open;

    Kind kind(Path const& path);
    // Makes an empty file or a folder in a folder that is there; Done too
    // where there is one of that kind.
    Outcome create(Path const& path, Kind kind);
    // What a folder holds, by name; nothing for what is no folder.
    std::optional<std::vector<std::pair<std::string, Kind>>> list(Path const& path);
    Outcome remove(Path const& path, bool recursive);

    // A file as it is now: its bytes, or where they are on the disk.
    struct Snapshot {
        std::uint64_t size = 0;
        double modified = 0; // seconds since the epoch
        std::string on_disk;
        std::vector<std::uint8_t> bytes;
    };
    std::optional<Snapshot> snapshot(Path const& path);

    // Opens a file to change it. `alone`: in place, and nobody else may have
    // it open. Otherwise: a copy (or with `keep` unset an empty file), which
    // takes the file's place when it is committed; several may be at it.
    std::shared_ptr<Open> open(Path const& path, bool alone, bool keep, Outcome& outcome);

    std::uint64_t used();
    // Everything is removed (the reader clears the site's data).
    void clear();
    std::filesystem::path const& directory() const { return m_directory; }

    // The most one origin may keep.
    static constexpr std::uint64_t quota = 10ull << 30;
    static constexpr std::uint64_t memory_quota = 512ull << 20;

private:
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

// A file open to be changed, which holds its lock until it goes.
class Storage::Open {
public:
    Open(std::shared_ptr<Storage> storage, Path path, bool alone);
    ~Open();
    Open(Open const&) = delete;
    Open& operator=(Open const&) = delete;

    std::uint64_t size();
    std::size_t read(std::uint64_t at, std::span<std::uint8_t> into);
    // Past its end the gap is zeros.
    Outcome write(std::uint64_t at, std::span<std::uint8_t const> bytes);
    Outcome truncate(std::uint64_t size);
    void flush();
    // The copy takes the file's place; then, as for abandon, it is over.
    Outcome commit();
    void abandon();
    bool over() const { return m_over; }

private:
    friend class Storage;
    bool room_for(std::uint64_t size); // with the storage's lock held
    void end(); // with the storage's lock held

    std::shared_ptr<Storage> m_storage;
    Path m_path;
    bool m_alone;
    bool m_over = false;
    std::shared_ptr<Content> m_content; // in memory
    std::filesystem::path m_file; // or on the disk
    std::fstream m_stream;
    std::uint64_t m_size = 0;
};

}
