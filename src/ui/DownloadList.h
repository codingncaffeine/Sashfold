#pragma once

// The reader's downloads: what was saved, from where, when, and where it
// landed — or why it could not be saved — and what is still on its way,
// held up, or was given up, with what picking it up again needs. Kept in
// the profile as downloads.json. It is what the downloads button lists and
// about:downloads manages; ui/DownloadManager.h does the downloading. The
// files themselves are the reader's: taking an entry off the list never
// touches a file that arrived whole.
//
// One list serves the window and every page's engine — a page's engine
// notes a download on its own thread, the window reads the list on its own —
// so every call takes the list's lock. Pure data: nothing here draws,
// fetches, or looks at the disk.

#include "net/Http.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

// Where a download stands.
enum class DownloadState : std::uint8_t {
    Done, // the file is whole and where `path` says
    Downloading,
    Waiting, // its turn has not come: as many are on their way as the reader wants at once
    Paused, // by the reader; what has arrived is kept
    Failed, // `error` says why; what had arrived is kept when it can be gone on from
    Canceled, // by the reader; nothing of it is kept
};

struct DownloadEntry {
    std::uint64_t id = 0; // the entry's own, given by the list
    std::string file_name; // as it was saved, or will be
    std::string path; // where it is; empty for one that is not whole
    std::string url; // where it came from
    std::string content_type;
    std::uint64_t bytes = 0; // how much has arrived: all of it, for one that is done
    std::int64_t time = 0; // seconds since the epoch, when it finished, or began
    std::string error; // why it failed; empty for one that did not
    DownloadState state = DownloadState::Done;
    std::uint64_t total = 0; // how large the server says it is; 0 when it did not say
    std::string partial; // the file what has arrived is in, until it is whole
    // The path the reader chose for it, where they are asked: the file is
    // put there when it is whole, in place of its name in the downloads
    // folder. Empty: it was not asked, or not answered yet.
    std::string destination;
    // What going on from the middle needs: whether the server serves
    // ranges of it, and what it called this version of it (its ETag, else
    // its Last-Modified), which the range is asked for against.
    bool ranges = false;
    std::string validator;
    std::string referrer;
    std::string container;
    // The file was whole and is not where it was saved any more, when it was
    // last looked for (DownloadManager::look_for_files). Not kept.
    bool missing = false;
    // What the server answered in place of the file, for one that failed so;
    // and the headers an extension asked to have sent for it. Not kept.
    int refused = 0;
    std::vector<net::Header> headers;

    bool unfinished() const { return state == DownloadState::Downloading || state == DownloadState::Waiting || state == DownloadState::Paused; }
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
    // One entry changed in place, as a change to the list; false for an id
    // that is not there.
    bool update(std::uint64_t id, std::function<void(DownloadEntry&)> const& change);
    // How much of one has arrived, which is told often: it moves progress()
    // and not changes(), so nothing is written to the profile for it.
    void note_progress(std::uint64_t id, std::uint64_t bytes);
    std::uint64_t progress() const;
    // How many are on their way now.
    std::size_t downloading() const;
    // How much of those has arrived and how much there is of them; no total
    // while one's size is not known.
    struct Amount {
        std::uint64_t arrived = 0;
        std::optional<std::uint64_t> total;
    };
    Amount amount_downloading() const;
    // The entries from one moment up to (not including) another; how many
    // went. clear(0, max) is everything.
    std::size_t clear(std::int64_t from, std::int64_t until);

    // As the profile keeps it (downloads.json), and read back in place of
    // what is held: false, nothing changed, for a text that is not that
    // file. One that was on its way when the file was written is read back
    // as failed, to be gone on with: nothing is downloading after a start
    // until the reader says so. A count that moves with every change, for
    // whoever writes it.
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
    std::uint64_t m_progress = 0;
};

// A size in words, as a list of files says it: "512 bytes", "1.5 KB",
// "12 MB", "1.2 GB" — in units of 1,000, as file managers count now.
std::string download_size_words(std::uint64_t bytes);

}
