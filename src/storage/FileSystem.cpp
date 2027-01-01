#include "storage/FileSystem.h"

#include "dom/Forms.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>

namespace sashfold::fs {

namespace {

double now_seconds()
{
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// A name as a file system anywhere takes it: a letter before it, so that none
// is a device's or a dot's, and everything but plain small letters and digits
// as its bytes' values, since some file systems know no case.
std::string on_disk_name(std::string const& name)
{
    static constexpr char hex[] = "0123456789abcdef";
    std::string out = "n";
    for (char const c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
            out.push_back(c);
        } else {
            auto const byte = static_cast<unsigned char>(c);
            out.push_back('%');
            out.push_back(hex[byte >> 4]);
            out.push_back(hex[byte & 0xF]);
        }
    }
    return out;
}

std::string name_from_disk(std::string const& file)
{
    auto const digit = [](char const c) { return c >= 'a' ? c - 'a' + 10 : c - '0'; };
    std::string out;
    for (std::size_t i = 1; i < file.size(); ++i) {
        if (file[i] == '%' && i + 2 < file.size()) {
            out.push_back(static_cast<char>(digit(file[i + 1]) * 16 + digit(file[i + 2])));
            i += 2;
        } else {
            out.push_back(file[i]);
        }
    }
    return out;
}

Path parent_of(Path const& path) { return Path(path.begin(), path.end() - 1); }

}

class KeptStorage::OpenFile final : public Storage::Open {
public:
    OpenFile(std::shared_ptr<KeptStorage> storage, Path path, bool alone);
    ~OpenFile() override;

    std::uint64_t size() override;
    std::size_t read(std::uint64_t at, std::span<std::uint8_t> into) override;
    Outcome write(std::uint64_t at, std::span<std::uint8_t const> bytes) override;
    Outcome truncate(std::uint64_t size) override;
    void flush() override;
    Outcome commit() override;
    void abandon() override;
    bool over() const override { return m_over; }

private:
    friend class KeptStorage;
    bool room_for(std::uint64_t size); // with the storage's lock held
    void end(); // with the storage's lock held

    std::shared_ptr<KeptStorage> m_storage;
    Path m_path;
    bool m_alone;
    std::atomic<bool> m_over = false;
    std::shared_ptr<Content> m_content; // in memory
    std::filesystem::path m_file; // or on the disk
    std::fstream m_stream;
    std::uint64_t m_size = 0;
};

KeptStorage::KeptStorage(std::filesystem::path directory)
    : m_directory(std::move(directory))
{
    if (m_directory.empty())
        return;
    // What was being written when an earlier run ended is nobody's.
    std::error_code error;
    std::filesystem::remove_all(m_directory / "writing", error);
    m_used = count_used();
}

std::filesystem::path KeptStorage::place(Path const& path) const
{
    std::filesystem::path out = m_directory / "root";
    for (std::string const& name : path)
        out /= on_disk_name(name);
    return out;
}

KeptStorage::Node* KeptStorage::node(Path const& path)
{
    Node* at = &m_root;
    for (std::string const& name : path) {
        auto const found = at->children.find(name);
        if (found == at->children.end())
            return nullptr;
        at = found->second.get();
    }
    return at;
}

Kind KeptStorage::kind_locked(Path const& path)
{
    if (path.empty())
        return Kind::Directory;
    if (m_directory.empty()) {
        Node const* const found = node(path);
        return !found ? Kind::None : found->file ? Kind::File : Kind::Directory;
    }
    std::error_code error;
    std::filesystem::file_status const status = std::filesystem::symlink_status(place(path), error);
    return std::filesystem::is_regular_file(status) ? Kind::File : std::filesystem::is_directory(status) ? Kind::Directory : Kind::None;
}

Kind KeptStorage::kind(Path const& path)
{
    std::lock_guard const lock(m_mutex);
    return kind_locked(path);
}

Outcome KeptStorage::create(Path const& path, Kind const kind)
{
    std::lock_guard const lock(m_mutex);
    if (Kind const there = kind_locked(path); there != Kind::None)
        return there == kind ? Outcome::Done : Outcome::WrongKind;
    if (kind_locked(parent_of(path)) != Kind::Directory)
        return Outcome::NotFound;
    if (m_directory.empty()) {
        auto made = std::make_unique<Node>();
        if (kind == Kind::File) {
            made->file = std::make_shared<Content>();
            made->file->modified = now_seconds();
        }
        node(parent_of(path))->children[path.back()] = std::move(made);
        return Outcome::Done;
    }
    std::error_code error;
    std::filesystem::path const at = place(path);
    std::filesystem::create_directories(at.parent_path(), error);
    if (kind == Kind::Directory)
        std::filesystem::create_directory(at, error);
    else
        std::ofstream(at, std::ios::binary).flush();
    return kind_locked(path) == kind ? Outcome::Done : Outcome::Failed;
}

std::optional<std::vector<std::pair<std::string, Kind>>> KeptStorage::list(Path const& path)
{
    std::lock_guard const lock(m_mutex);
    if (kind_locked(path) != Kind::Directory)
        return std::nullopt;
    std::vector<std::pair<std::string, Kind>> out;
    if (m_directory.empty()) {
        for (auto const& [name, child] : node(path)->children)
            out.emplace_back(name, child->file ? Kind::File : Kind::Directory);
        return out;
    }
    std::error_code error;
    std::filesystem::directory_iterator it(place(path), error);
    for (std::filesystem::directory_iterator const end; !error && it != end; it.increment(error)) {
        std::string const file = it->path().filename().string();
        std::error_code probe;
        if (file.starts_with("n"))
            out.emplace_back(name_from_disk(file), it->is_directory(probe) ? Kind::Directory : Kind::File);
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool KeptStorage::locked_at_or_under(Path const& path) const
{
    return std::any_of(m_locks.begin(), m_locks.end(), [&](auto const& lock) {
        return lock.first.size() >= path.size() && std::equal(path.begin(), path.end(), lock.first.begin());
    });
}

Outcome KeptStorage::remove(Path const& path, bool const recursive)
{
    std::lock_guard const lock(m_mutex);
    Kind const there = kind_locked(path);
    if (there == Kind::None || path.empty())
        return Outcome::NotFound;
    if (locked_at_or_under(path))
        return Outcome::Locked;
    if (m_directory.empty()) {
        if (!recursive && !node(path)->children.empty())
            return Outcome::NotEmpty;
        node(parent_of(path))->children.erase(path.back());
    } else {
        std::error_code error;
        std::filesystem::path const at = place(path);
        if (there == Kind::Directory && !recursive && !std::filesystem::is_empty(at, error))
            return Outcome::NotEmpty;
        std::filesystem::remove_all(at, error);
        if (kind_locked(path) != Kind::None)
            return Outcome::Failed;
    }
    m_used = count_used();
    return Outcome::Done;
}

std::optional<Storage::Snapshot> KeptStorage::snapshot(Path const& path)
{
    std::lock_guard const lock(m_mutex);
    if (kind_locked(path) != Kind::File)
        return std::nullopt;
    Snapshot out;
    if (m_directory.empty()) {
        Content const& content = *node(path)->file;
        out.size = content.bytes.size();
        out.modified = content.modified;
        out.bytes = content.bytes;
        return out;
    }
    std::error_code error;
    std::filesystem::path const at = place(path);
    out.size = std::filesystem::file_size(at, error);
    out.modified = dom::forms::file_modified_seconds(at.string());
    out.on_disk = dom::forms::file_on_disk(at.string(), out.size, out.modified);
    return error ? std::nullopt : std::optional<Snapshot>(std::move(out));
}

std::shared_ptr<Storage::Open> KeptStorage::open(Path const& path, bool const alone, bool const keep, Outcome& outcome)
{
    std::lock_guard const lock(m_mutex);
    if (Kind const there = kind_locked(path); there != Kind::File) {
        outcome = there == Kind::None ? Outcome::NotFound : Outcome::WrongKind;
        return nullptr;
    }
    auto const held = m_locks.find(path);
    if (held != m_locks.end() && (alone || held->second < 0)) {
        outcome = Outcome::Locked;
        return nullptr;
    }
    outcome = Outcome::Failed;
    std::shared_ptr<Content> content;
    std::filesystem::path file;
    std::fstream stream;
    std::uint64_t size = 0;
    if (m_directory.empty()) {
        std::shared_ptr<Content> const& there = node(path)->file;
        content = alone ? there : std::make_shared<Content>();
        if (!alone && keep)
            content->bytes = there->bytes;
    } else {
        std::error_code error;
        file = place(path);
        if (!alone) {
            std::filesystem::path const folder = m_directory / "writing";
            std::filesystem::create_directories(folder, error);
            std::filesystem::path const copy = folder / std::to_string(++m_made);
            if (keep)
                std::filesystem::copy_file(file, copy, std::filesystem::copy_options::overwrite_existing, error);
            else
                std::ofstream(copy, std::ios::binary | std::ios::trunc).flush();
            file = copy;
        }
        size = std::filesystem::file_size(file, error);
        stream.open(file, std::ios::binary | std::ios::in | std::ios::out);
        if (error || !stream) {
            if (!alone)
                std::filesystem::remove(file, error);
            return nullptr;
        }
    }
    auto made = std::make_shared<OpenFile>(shared_from_this(), path, alone);
    made->m_content = std::move(content);
    made->m_file = std::move(file);
    made->m_stream = std::move(stream);
    made->m_size = size;
    int& count = m_locks[path];
    count = alone ? -1 : count + 1;
    outcome = Outcome::Done;
    return made;
}

std::uint64_t KeptStorage::count_used()
{
    std::uint64_t total = 0;
    if (m_directory.empty()) {
        std::vector<Node const*> left { &m_root };
        while (!left.empty()) {
            Node const* const at = left.back();
            left.pop_back();
            if (at->file)
                total += at->file->bytes.size();
            for (auto const& [name, child] : at->children)
                left.push_back(child.get());
        }
        return total;
    }
    std::error_code error;
    std::filesystem::recursive_directory_iterator it(m_directory, error);
    for (std::filesystem::recursive_directory_iterator const end; !error && it != end; it.increment(error)) {
        std::error_code probe;
        std::uint64_t const size = it->is_regular_file(probe) ? it->file_size(probe) : 0;
        total += probe ? 0 : size;
    }
    return total;
}

std::uint64_t KeptStorage::used()
{
    std::lock_guard const lock(m_mutex);
    return m_used;
}

void KeptStorage::clear()
{
    std::lock_guard const lock(m_mutex);
    m_root.children.clear();
    if (!m_directory.empty()) {
        std::error_code error;
        std::filesystem::remove_all(m_directory / "root", error);
    }
    m_used = count_used();
}

KeptStorage::OpenFile::OpenFile(std::shared_ptr<KeptStorage> storage, Path path, bool const alone)
    : m_storage(std::move(storage))
    , m_path(std::move(path))
    , m_alone(alone)
{
}

KeptStorage::OpenFile::~OpenFile() { abandon(); }

std::uint64_t KeptStorage::OpenFile::size()
{
    std::lock_guard const lock(m_storage->m_mutex);
    return m_content ? m_content->bytes.size() : m_size;
}

std::size_t KeptStorage::OpenFile::read(std::uint64_t const at, std::span<std::uint8_t> const into)
{
    std::lock_guard const lock(m_storage->m_mutex);
    std::uint64_t const size = m_content ? m_content->bytes.size() : m_size;
    if (at >= size || into.empty())
        return 0;
    std::size_t const count = static_cast<std::size_t>(std::min<std::uint64_t>(into.size(), size - at));
    if (m_content) {
        std::memcpy(into.data(), m_content->bytes.data() + at, count);
        return count;
    }
    m_stream.clear();
    m_stream.seekg(static_cast<std::streamoff>(at));
    m_stream.read(reinterpret_cast<char*>(into.data()), static_cast<std::streamsize>(count));
    return static_cast<std::size_t>(std::max<std::streamsize>(0, m_stream.gcount()));
}

bool KeptStorage::OpenFile::room_for(std::uint64_t const size)
{
    std::uint64_t const had = m_content ? m_content->bytes.size() : m_size;
    if (size <= had) {
        m_storage->m_used -= std::min(m_storage->m_used, had - size);
        return true;
    }
    std::uint64_t const most = m_content ? memory_quota : quota;
    if (size > most || m_storage->m_used + (size - had) > most)
        return false;
    m_storage->m_used += size - had;
    return true;
}

Outcome KeptStorage::OpenFile::write(std::uint64_t const at, std::span<std::uint8_t const> const bytes)
{
    std::lock_guard const lock(m_storage->m_mutex);
    if (m_over)
        return Outcome::Failed;
    if (bytes.empty())
        return Outcome::Done;
    if (at > quota)
        return Outcome::Full;
    std::uint64_t const had = m_content ? m_content->bytes.size() : m_size;
    std::uint64_t const size = std::max<std::uint64_t>(had, at + bytes.size());
    if (!room_for(size))
        return Outcome::Full;
    if (m_content) {
        m_content->bytes.resize(static_cast<std::size_t>(size));
        std::memcpy(m_content->bytes.data() + at, bytes.data(), bytes.size());
        m_content->modified = now_seconds();
        return Outcome::Done;
    }
    m_stream.clear();
    m_stream.seekp(static_cast<std::streamoff>(at));
    m_stream.write(reinterpret_cast<char const*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!m_stream)
        return Outcome::Full;
    m_size = size;
    return Outcome::Done;
}

Outcome KeptStorage::OpenFile::truncate(std::uint64_t const size)
{
    std::lock_guard const lock(m_storage->m_mutex);
    if (m_over)
        return Outcome::Failed;
    if (!room_for(size))
        return Outcome::Full;
    if (m_content) {
        m_content->bytes.resize(static_cast<std::size_t>(size));
        m_content->modified = now_seconds();
        return Outcome::Done;
    }
    m_stream.clear();
    m_stream.flush();
    std::error_code error;
    std::filesystem::resize_file(m_file, size, error);
    if (error)
        return Outcome::Failed;
    m_size = size;
    return Outcome::Done;
}

void KeptStorage::OpenFile::flush()
{
    std::lock_guard const lock(m_storage->m_mutex);
    if (m_stream.is_open())
        m_stream.flush();
}

void KeptStorage::OpenFile::end()
{
    m_over = true;
    if (m_stream.is_open())
        m_stream.close();
    auto const held = m_storage->m_locks.find(m_path);
    if (held != m_storage->m_locks.end() && (held->second < 0 || --held->second == 0))
        m_storage->m_locks.erase(held);
}

Outcome KeptStorage::OpenFile::commit()
{
    std::lock_guard const lock(m_storage->m_mutex);
    if (m_over)
        return Outcome::Failed;
    end();
    Outcome outcome = Outcome::Done;
    if (m_storage->kind_locked(parent_of(m_path)) != Kind::Directory) {
        outcome = Outcome::NotFound;
    } else if (m_content) {
        m_content->modified = now_seconds();
        std::unique_ptr<Node>& place = m_storage->node(parent_of(m_path))->children[m_path.back()];
        if (!place)
            place = std::make_unique<Node>();
        place->file = m_content;
    } else {
        std::error_code error;
        std::filesystem::rename(m_file, m_storage->place(m_path), error);
        if (error)
            outcome = Outcome::Failed;
    }
    if (outcome != Outcome::Done && !m_file.empty()) {
        std::error_code error;
        std::filesystem::remove(m_file, error);
    }
    m_storage->m_used = m_storage->count_used();
    return outcome;
}

void KeptStorage::OpenFile::abandon()
{
    std::lock_guard const lock(m_storage->m_mutex);
    if (m_over)
        return;
    end();
    if (!m_alone && !m_file.empty()) {
        std::error_code error;
        std::filesystem::remove(m_file, error);
    }
    if (!m_alone)
        m_storage->m_used = m_storage->count_used();
}

}
