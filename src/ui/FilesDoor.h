#pragma once

// The files an origin's scripts keep (storage/FileSystem.h) as a page reaches
// them. The files and whatever is open among them are the window's side's;
// the page's side has a storage of its own that asks for each thing with a
// message of bytes (core/Wire.h), so that it may be in another process.
//
// A connection is one origin's in one container, chosen by the window's side
// when it is made and never named in a message. It is its users', not a
// tab's: a shared worker goes on with it after the page that began it. What
// is open through a connection is closed when the connection ends.
//
// The order of Question and Answer is the wire's: a new one goes at its end.

#include "core/Wire.h"
#include "storage/FileSystem.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace sashfold::ui::files {

// The most bytes of a file one message carries: what is longer goes in parts.
inline constexpr std::uint32_t part = 4u << 20;

struct KindOf {
    fs::Path path;
    template<typename Wire> void fields(Wire& wire) { wire(path); }
    bool operator==(KindOf const&) const = default;
};
struct Create {
    fs::Path path;
    bool folder = false;
    template<typename Wire> void fields(Wire& wire) { wire(path, folder); }
    bool operator==(Create const&) const = default;
};
struct List {
    fs::Path path;
    template<typename Wire> void fields(Wire& wire) { wire(path); }
    bool operator==(List const&) const = default;
};
struct Remove {
    fs::Path path;
    bool recursive = false;
    template<typename Wire> void fields(Wire& wire) { wire(path, recursive); }
    bool operator==(Remove const&) const = default;
};
struct Snapshot {
    fs::Path path;
    template<typename Wire> void fields(Wire& wire) { wire(path); }
    bool operator==(Snapshot const&) const = default;
};
struct Used {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Used const&) const = default;
};
struct Open {
    fs::Path path;
    bool alone = false;
    bool keep = false;
    template<typename Wire> void fields(Wire& wire) { wire(path, alone, keep); }
    bool operator==(Open const&) const = default;
};
// Of a file that is open, by the number it was given.
struct Read {
    std::uint64_t file = 0;
    std::uint64_t at = 0;
    std::uint32_t count = 0; // no more than `part`
    template<typename Wire> void fields(Wire& wire) { wire(file, at, count); }
    bool operator==(Read const&) const = default;
};
struct Write {
    std::uint64_t file = 0;
    std::uint64_t at = 0;
    std::vector<std::uint8_t> bytes;
    template<typename Wire> void fields(Wire& wire) { wire(file, at, bytes); }
    bool operator==(Write const&) const = default;
};
struct Truncate {
    std::uint64_t file = 0;
    std::uint64_t size = 0;
    template<typename Wire> void fields(Wire& wire) { wire(file, size); }
    bool operator==(Truncate const&) const = default;
};
struct OfFile {
    enum class What : std::uint8_t { Size, Flush, Commit, Abandon };
    std::uint64_t file = 0;
    What what = What::Size;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(file);
        wire.word(what, What::Abandon);
    }
    bool operator==(OfFile const&) const = default;
};

// A file a Snapshot was of, if it is still as it was then. The open file comes
// beside the answer.
struct OpenAsItWas {
    fs::Path path;
    std::uint64_t size = 0;
    double modified = 0;
    template<typename Wire> void fields(Wire& wire) { wire(path, size, modified); }
    bool operator==(OpenAsItWas const&) const = default;
};

using Question = std::variant<KindOf, Create, List, Remove, Snapshot, Used, Open, Read, Write, Truncate, OfFile, OpenAsItWas>;

// The question could not be read, or is of a file that is not open.
struct Refused {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Refused const&) const = default;
};
struct KindIs {
    fs::Kind kind = fs::Kind::None;
    template<typename Wire> void fields(Wire& wire) { wire.word(kind, fs::Kind::Directory); }
    bool operator==(KindIs const&) const = default;
};
struct Went {
    fs::Outcome outcome = fs::Outcome::Failed;
    template<typename Wire> void fields(Wire& wire) { wire.word(outcome, fs::Outcome::Failed); }
    bool operator==(Went const&) const = default;
};
struct Listed {
    struct One {
        std::string name;
        bool folder = false;
        template<typename Wire> void fields(Wire& wire) { wire(name, folder); }
        bool operator==(One const&) const = default;
    };
    std::optional<std::vector<One>> entries;
    template<typename Wire> void fields(Wire& wire) { wire(entries); }
    bool operator==(Listed const&) const = default;
};
struct SnapshotIs {
    bool there = false;
    std::uint64_t size = 0;
    double modified = 0;
    bool on_disk = false; // to be read by opening it (OpenAsItWas); or `bytes` is it all
    std::vector<std::uint8_t> bytes;
    template<typename Wire> void fields(Wire& wire) { wire(there, size, modified, on_disk, bytes); }
    bool operator==(SnapshotIs const&) const = default;
};
struct Count {
    std::uint64_t count = 0;
    template<typename Wire> void fields(Wire& wire) { wire(count); }
    bool operator==(Count const&) const = default;
};
struct Opened {
    fs::Outcome outcome = fs::Outcome::Failed;
    std::uint64_t file = 0;
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(outcome, fs::Outcome::Failed);
        wire(file);
    }
    bool operator==(Opened const&) const = default;
};
struct Bytes {
    std::vector<std::uint8_t> bytes;
    template<typename Wire> void fields(Wire& wire) { wire(bytes); }
    bool operator==(Bytes const&) const = default;
};

struct OpenedAsItWas {
    bool gone = false;
    template<typename Wire> void fields(Wire& wire) { wire(gone); }
    bool operator==(OpenedAsItWas const&) const = default;
};

using Answer = std::variant<Refused, KindIs, Went, Listed, SnapshotIs, Count, Opened, Bytes, OpenedAsItWas>;

// An answer may have an open file with it, which is no bytes.
struct Answered {
    std::vector<std::uint8_t> bytes;
    std::shared_ptr<platform::HeldFile> file = {};
};

// A connection as the page has it, wherever the window is. Safe from any thread.
class Door {
public:
    virtual ~Door() = default;
    virtual Answered answer(std::vector<std::uint8_t> const& question) = 0;
};

// The window's side of a connection. Safe from any thread.
class Connection final : public Door {
public:
    explicit Connection(std::shared_ptr<fs::Storage> storage);
    Answered answer(std::vector<std::uint8_t> const& question) override;

private:
    std::shared_ptr<fs::Storage::Open> opened(std::uint64_t number);

    std::shared_ptr<fs::Storage> m_storage;
    std::mutex m_mutex; // over the two below
    std::map<std::uint64_t, std::shared_ptr<fs::Storage::Open>> m_open;
    std::uint64_t m_last = 0;
};

// The page's side: a storage like any other to the scripts.
std::shared_ptr<fs::Storage> asking_storage(std::shared_ptr<Door> connection);

}
