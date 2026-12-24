#pragma once

// about:history: the reader's visits, the latest first and a day at a time,
// each with when it was, what the page is called and where it is, and what
// can be done about it; a search over all of them; and a view of its own for
// clearing browsing data by how far back it goes. It is laid out as the
// bookmarks page is, and acts the same way: a link or a form of the page
// names what is asked in the page's own address, the shell does it and draws
// the page again. Pure: the shell hands in the visits and says when each was
// in the reader's own time.

#include "ui/History.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

// What an address of the page asks for, read from its query: what is looked
// at, and what is to be done.
struct HistoryRequest {
    std::string search; // the words visits are looked for by
    std::size_t page = 0; // which page of the list: 0 the latest visits
    bool clear_view = false; // the view browsing data is cleared from

    std::optional<std::uint64_t> remove; // one visit
    std::optional<std::string> forget; // every visit to an address
    bool clear = false; // the clearing form, sent
    std::string range; // "hour", "day", "week", "month" or "all"
    bool history = false; // what of it to clear
    bool cookies = false;
    bool cache = false;

    // Whether it changes anything: such an address is not one to come back
    // to, and the entry keeps the view's.
    bool acts() const { return remove || forget || clear; }
};

HistoryRequest history_request_of(std::optional<std::string> const& url_query);
// The address of the view a request shows, without what it asked to be done.
std::string history_view_address(HistoryRequest const& view);

// How far back a range reaches: the moment it begins at, in seconds since
// the epoch, as of `now` — 0 for all time — and nothing for a name that is
// no range. And the range in words, as a sentence ends with it.
std::optional<std::int64_t> history_range_start(std::string_view range, std::int64_t now);
std::string history_range_words(std::string_view range);

// A visit as the list shows it: with the day it was on, as its heading
// says it ("Today — Wednesday, December 23, 2026"), and the time of day.
struct HistoryRow {
    HistoryVisit visit;
    std::string day;
    std::string time;
};

struct HistoryPageContent {
    HistoryRequest view;
    std::vector<HistoryRow> rows; // the page of the list shown, the latest first
    std::size_t total = 0; // how many visits the list has in all (or the search found)
    std::size_t per_page = 150;
    std::size_t kept = 0; // every visit history holds
    int kept_days = 90; // how long the reader has visits kept; 0: none is
    std::string notice; // what was just done, in words; empty for nothing
};

std::string history_page(HistoryPageContent const& content);

// A day's heading and a time of day in words, from the calendar's numbers:
// "Wednesday, December 23, 2026" (weekday 0 is Sunday) and "2:05 PM".
std::string history_day_words(int year, int month, int day, int weekday);
std::string history_time_words(int hour, int minute);

}
