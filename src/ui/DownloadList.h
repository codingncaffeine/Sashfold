#pragma once

// The reader's downloads: what was saved, from where, when, and where it
// landed — or why it could not be saved — kept in the profile as
// downloads.json. It is what the downloads button lists and about:downloads
// manages. The files themselves are the reader's: taking an entry off the
// list never touches its file.
//
// One list serves the window and every page's engine — a page's engine
// notes a download on its own thread, the window reads the list on its own —
// so every call takes the list's lock. Pure data: nothing here draws,
// fetches, or looks at the disk.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

struct DownloadEntry {
    std::uint64_t id = 0; // the entry's own, given by the list
    std::string file_name; // as it was saved
    std::string path; // where it is; empty for one that failed
    std::string url; // where it came from
    std::string content_type;
    std::uint64_t bytes = 0;
    std::int64_t time = 0; // seconds since the epoch, when it finished
    std::string error; // why it failed; empty for one that was saved
};

class DownloadList {
public:
    // How many are kept: past that the oldest go.
    static constexpr std::size_t kept = 1000;

    // A download that finished or failed; the id it was given.
    std::uint64_t add(DownloadEntry entry);
    // The latest first: all of them, or those whose name or address holds
    // every one of the words, whatever their case.
    std::vector<DownloadEntry> entries(std::string_view words = {}) const;
    std::optional<DownloadEntry> find(std::uint64_t id) const;
    std::size_t size() const;

    bool remove(std::uint64_t id);
    // The entries from one moment up to (not including) another; how many
    // went. clear(0, max) is everything.
    std::size_t clear(std::int64_t from, std::int64_t until);

    // As the profile keeps it (downloads.json), and read back in place of
    // what is held: false, nothing changed, for a text that is not that
    // file. A count that moves with every change, for whoever writes it.
    std::string json() const;
    bool restore(std::string_view json);
    std::uint64_t changes() const;
    // How many downloads have been added since the list was made or read
    // back: news, for whoever shows that there is some.
    std::uint64_t additions() const;

private:
    mutable std::mutex m_mutex;
    std::vector<DownloadEntry> m_entries; // in the order they were made
    std::uint64_t m_next_id = 1;
    std::uint64_t m_changes = 0;
    std::uint64_t m_additions = 0;
};

// A size in words, as a list of files says it: "512 bytes", "1.5 KB",
// "12 MB", "1.2 GB" — in units of 1,000, as file managers count now.
std::string download_size_words(std::uint64_t bytes);

}
