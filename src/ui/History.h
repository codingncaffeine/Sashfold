#pragma once

// The reader's history: every page visited, when, and what it was called,
// kept in the profile as history.json — what the history page lists and
// searches, what the address bar suggests from, and what "clear browsing
// data" takes away by time. Visits older than ninety days are let go of.
//
// One history serves the window and every page's engine: a page's engine
// notes its visits on its own thread, the window reads them on its own, so
// every call takes the history's lock. Pure data: nothing here draws or
// fetches.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sashfold::ui {

// One visit, as the history page shows it.
struct HistoryVisit {
    std::uint64_t id = 0; // the visit's own, for taking it away
    std::int64_t time = 0; // seconds since the epoch
    std::string url;
    std::string title;
};

// An address the reader has been to, as the address bar offers it: ranked
// by how often and how lately it was visited, and by whether it was typed.
struct HistorySuggestion {
    std::string url;
    std::string title;
    double score = 0;
    std::uint32_t visits = 0;
    std::int64_t last = 0;
};

class History {
public:
    // How long a visit is kept, and how many at most.
    static constexpr std::int64_t kept_seconds = 90 * 24 * 60 * 60;
    static constexpr std::size_t kept_visits = 100000;

    // Whether an address is one history keeps: a page of the web or a
    // file, of a length a list can show — not the browser's own pages, a
    // page's source or its reader view, nor an address that is a script or
    // a document in itself.
    static bool keeps(std::string_view url);

    // A page was gone to. `typed`: the reader wrote its address out, which
    // counts for more when addresses are suggested.
    void visit(std::string_view url, std::string_view title, std::int64_t time, bool typed = false);
    // What a page turned out to be called, once it is known or has changed.
    void set_title(std::string_view url, std::string_view title);

    // The visits, the latest first: all of them, or those whose title or
    // address holds every one of the words, whatever their case. `skip` and
    // `limit` take a page of them; `total`, when asked for, is how many
    // there are in all.
    std::vector<HistoryVisit> visits(std::string_view words, std::size_t limit, std::size_t skip = 0,
        std::size_t* total = nullptr) const;
    std::size_t size() const; // the visits kept
    // How often an address was gone to, of the visits kept.
    std::uint32_t visit_count(std::string_view url) const;

    bool remove_visit(std::uint64_t id);
    // Every visit to an address; how many went.
    std::size_t remove_url(std::string_view url);
    // The visits from one moment up to (not including) another; how many
    // went. clear(0, max) is everything.
    std::size_t clear(std::int64_t from, std::int64_t until);
    // The visits older than history keeps, as of `now`, are let go of.
    void expire(std::int64_t now);
    // How long the reader has visits kept, in days: kept_seconds' worth
    // unless set, and none at all — no visit is taken — for 0.
    void set_kept_days(int days);
    int kept_days() const;

    // The addresses that best answer what has been typed so far — a part of
    // the host or the path, or words of the title — best first: at most
    // `limit`, none for nothing typed.
    std::vector<HistorySuggestion> suggest(std::string_view typed, std::int64_t now, std::size_t limit) const;

    // The sites gone to most, and most lately, best first: one for each
    // host but those left out, by the page of it that was gone to most.
    std::vector<HistorySuggestion> most_visited(std::int64_t now, std::size_t limit, std::span<std::string const> without = {}) const;

    // As the profile keeps it (history.json), and read back in place of
    // what is held: false, nothing changed, for a text that is not that
    // file. A count that moves with every change, for whoever writes it.
    std::string json() const;
    bool restore(std::string_view json);
    std::uint64_t changes() const;

private:
    struct Page {
        std::string url;
        std::string title;
        // Both in lower case, kept beside them: what is searched, at every
        // letter the reader types, without being made again each time.
        std::string lower_url;
        std::string lower_title;
        std::uint32_t visits = 0;
        std::uint32_t typed = 0;
        std::int64_t last = 0;
    };
    struct Visit {
        std::uint64_t id = 0;
        std::int64_t time = 0;
        std::uint32_t page = 0;
        bool typed = false;
    };

    std::uint32_t page_of(std::string_view url); // made when new
    void forget_visit_of(Visit const& visit); // its page's counts
    void recount(); // every page's counts from the visits, pages without one dropped

    mutable std::mutex m_mutex;
    int m_kept_days = static_cast<int>(kept_seconds / (24 * 60 * 60));
    std::vector<Page> m_pages;
    std::unordered_map<std::string, std::uint32_t> m_index; // by address
    std::vector<Visit> m_visits; // in the order they were made
    std::uint64_t m_next_id = 1;
    std::uint64_t m_changes = 0;
};

}
