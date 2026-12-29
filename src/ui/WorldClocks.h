#pragma once

// The new-tab page's clocks for other places: which time zones the reader
// keeps an eye on, each under a name of the reader's own, what a few typed
// words mean as a time zone, and what the clock of one says at a moment.
// The zones are the IANA database's, which the engine carries
// (js/TimeZone.h), so a clock means the same on every machine.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

struct WorldClock {
    std::string zone; // the database's name: "Asia/Tokyo"
    std::string name; // the reader's own for it; empty: the place the zone is named after
    bool operator==(WorldClock const&) const = default;
};

// As many as the page shows, as the browsers that have them show.
inline constexpr std::size_t max_world_clocks = 4;

// The clocks a setting's text names — "Asia/Tokyo=Home|Europe/London" —
// in order: its entries between | signs, each a zone and, after an = sign,
// a name. What is no zone of the database is left out, and so is whatever
// comes after the last clock the page shows.
std::vector<WorldClock> world_clocks_of(std::string_view setting);
std::string world_clocks_text(std::span<WorldClock const> clocks);
// Whether a setting's text is clocks and nothing else; why not, in words.
bool valid_world_clocks(std::string_view setting, std::string& why_not);

// The place a zone is named after: "America/New_York" is "New York".
std::string place_of(std::string_view zone);
// What a clock is called on the page: the reader's name for it, else its place.
std::string label_of(WorldClock const& clock);

// The zone a reader's words mean: a zone by its own name, whatever the
// letters' case ("europe/paris"), a place a zone is named after ("tokyo",
// "new york") or the beginning of one when only one begins so, or one of
// the large cities the database files under another ("mumbai"). With no zone or several to choose from there is none, and
// `near` holds the zones the words could have meant, a handful at most.
struct ZoneAnswer {
    std::optional<std::string> zone;
    std::vector<std::string> near;
};
ZoneAnswer find_time_zone(std::string_view words);

// What a zone's clock says at a moment (seconds since the epoch), and how
// many days its date is from the reader's own (-1, 0 or 1 in any real case):
// the reader's date as their own clock has it. Nothing for a zone the
// database lacks.
struct WorldClockTime {
    int hour = 0;
    int minute = 0;
    int day_offset = 0;
};
std::optional<WorldClockTime> world_clock_time(std::string const& zone, std::int64_t unix_seconds, int local_year, int local_month,
    int local_day);

}
