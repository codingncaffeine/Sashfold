#include "ui/WorldClocks.h"

#include "js/TimeZone.h"

#include <algorithm>
#include <array>
#include <memory>
#include <utility>

namespace sashfold::ui {

namespace {

constexpr std::size_t max_name_bytes = 40;

std::string_view trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return text;
}

// A place's name as it is compared: ASCII letters lowered, and the marks
// people leave out or write differently — underscores, hyphens, periods,
// commas — read as spaces, runs of them as one.
std::string folded(std::string_view text)
{
    std::string out;
    for (char const c : text) {
        bool const gap = c == ' ' || c == '_' || c == '-' || c == '.' || c == ',' || c == '\t';
        if (gap) {
            if (!out.empty() && out.back() != ' ')
                out += ' ';
        } else {
            out += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        }
    }
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

std::string_view last_part(std::string_view zone)
{
    std::size_t const slash = zone.rfind('/');
    return slash == std::string_view::npos ? zone : zone.substr(slash + 1);
}

bool sound_name(std::string_view name)
{
    return name.size() <= max_name_bytes && std::none_of(name.begin(), name.end(), [](char const c) {
        auto const byte = static_cast<unsigned char>(c);
        return byte < 0x20 || byte == 0x7f || c == '|';
    });
}

// Large cities that the database files under another city's zone, by the
// name people type.
constexpr auto k_cities = std::to_array<std::pair<std::string_view, std::string_view>>({
    { "abu dhabi", "Asia/Dubai" },
    { "ankara", "Europe/Istanbul" },
    { "atlanta", "America/New_York" },
    { "austin", "America/Chicago" },
    { "bangalore", "Asia/Kolkata" },
    { "barcelona", "Europe/Madrid" },
    { "beijing", "Asia/Shanghai" },
    { "bengaluru", "Asia/Kolkata" },
    { "boston", "America/New_York" },
    { "brasilia", "America/Sao_Paulo" },
    { "calgary", "America/Edmonton" },
    { "canberra", "Australia/Sydney" },
    { "cape town", "Africa/Johannesburg" },
    { "chennai", "Asia/Kolkata" },
    { "dallas", "America/Chicago" },
    { "delhi", "Asia/Kolkata" },
    { "edinburgh", "Europe/London" },
    { "frankfurt", "Europe/Berlin" },
    { "geneva", "Europe/Zurich" },
    { "glasgow", "Europe/London" },
    { "guangzhou", "Asia/Shanghai" },
    { "hamburg", "Europe/Berlin" },
    { "hanoi", "Asia/Bangkok" },
    { "houston", "America/Chicago" },
    { "hyderabad", "Asia/Kolkata" },
    { "islamabad", "Asia/Karachi" },
    { "las vegas", "America/Los_Angeles" },
    { "manchester", "Europe/London" },
    { "miami", "America/New_York" },
    { "milan", "Europe/Rome" },
    { "minneapolis", "America/Chicago" },
    { "montreal", "America/Toronto" },
    { "mumbai", "Asia/Kolkata" },
    { "munich", "Europe/Berlin" },
    { "new delhi", "Asia/Kolkata" },
    { "osaka", "Asia/Tokyo" },
    { "ottawa", "America/Toronto" },
    { "philadelphia", "America/New_York" },
    { "portland", "America/Los_Angeles" },
    { "pretoria", "Africa/Johannesburg" },
    { "quebec", "America/Toronto" },
    { "rio de janeiro", "America/Sao_Paulo" },
    { "saint petersburg", "Europe/Moscow" },
    { "salt lake city", "America/Denver" },
    { "san diego", "America/Los_Angeles" },
    { "san francisco", "America/Los_Angeles" },
    { "seattle", "America/Los_Angeles" },
    { "shenzhen", "Asia/Shanghai" },
    { "st louis", "America/Chicago" },
    { "st petersburg", "Europe/Moscow" },
    { "tel aviv", "Asia/Jerusalem" },
    { "the hague", "Europe/Amsterdam" },
    { "washington", "America/New_York" },
    { "washington dc", "America/New_York" },
    { "wellington", "Pacific/Auckland" },
    { "wuhan", "Asia/Shanghai" },
});

// Days from 1970-01-01 to a date of the proleptic Gregorian calendar.
std::int64_t days_from_civil(std::int64_t year, int month, int day)
{
    year -= month <= 2 ? 1 : 0;
    std::int64_t const era = (year >= 0 ? year : year - 399) / 400;
    std::int64_t const year_of_era = year - era * 400;
    std::int64_t const day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    std::int64_t const day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + day_of_era - 719468;
}

std::int64_t floor_div(std::int64_t a, std::int64_t b)
{
    return a / b - ((a % b != 0 && (a < 0) != (b < 0)) ? 1 : 0);
}

}

std::vector<WorldClock> world_clocks_of(std::string_view setting)
{
    std::vector<WorldClock> clocks;
    while (!setting.empty() && clocks.size() < max_world_clocks) {
        std::size_t const bar = setting.find('|');
        std::string_view entry = trimmed(setting.substr(0, bar));
        setting = bar == std::string_view::npos ? std::string_view() : setting.substr(bar + 1);
        std::size_t const equals = entry.find('=');
        std::string_view const zone = trimmed(entry.substr(0, equals));
        std::string_view const name = equals == std::string_view::npos ? std::string_view() : trimmed(entry.substr(equals + 1));
        std::optional<std::string> listed = js::time_zone_database_name(zone);
        if (!listed || !sound_name(name))
            continue;
        clocks.push_back({ std::move(*listed), std::string(name) });
    }
    return clocks;
}

std::string world_clocks_text(std::span<WorldClock const> clocks)
{
    std::string text;
    for (WorldClock const& clock : clocks) {
        if (!text.empty())
            text += '|';
        text += clock.zone;
        if (!clock.name.empty())
            text += '=' + clock.name;
    }
    return text;
}

bool valid_world_clocks(std::string_view setting, std::string& why_not)
{
    std::size_t count = 0;
    std::string_view rest = trimmed(setting);
    while (!rest.empty()) {
        std::size_t const bar = rest.find('|');
        std::string_view const entry = trimmed(rest.substr(0, bar));
        rest = bar == std::string_view::npos ? std::string_view() : rest.substr(bar + 1);
        std::size_t const equals = entry.find('=');
        std::string_view const zone = trimmed(entry.substr(0, equals));
        std::string_view const name = equals == std::string_view::npos ? std::string_view() : trimmed(entry.substr(equals + 1));
        if (!js::time_zone_database_name(zone)) {
            why_not = "\"" + std::string(zone) + "\" is not a time zone. Write one as Europe/Paris or Asia/Tokyo.";
            return false;
        }
        if (!sound_name(name)) {
            why_not = "A clock's name is forty letters at most.";
            return false;
        }
        if (++count > max_world_clocks) {
            why_not = "The new-tab page shows four clocks for other places at most.";
            return false;
        }
    }
    return true;
}

std::string place_of(std::string_view zone)
{
    std::string place(last_part(zone));
    std::replace(place.begin(), place.end(), '_', ' ');
    return place;
}

std::string label_of(WorldClock const& clock)
{
    return clock.name.empty() ? place_of(clock.zone) : clock.name;
}

ZoneAnswer find_time_zone(std::string_view words)
{
    ZoneAnswer answer;
    words = trimmed(words);
    if (words.empty() || words.size() > 80)
        return answer;
    // A zone by its own name, a space written for its underscore or not.
    {
        std::string named(words);
        std::replace(named.begin(), named.end(), ' ', '_');
        if (std::optional<std::string> listed = js::time_zone_database_name(named)) {
            answer.zone = std::move(*listed);
            return answer;
        }
    }
    std::string const wanted = folded(words);
    if (wanted.empty())
        return answer;
    for (auto const& [city, zone] : k_cities) {
        if (city == wanted) {
            answer.zone = std::string(zone);
            return answer;
        }
    }
    // A place a zone is named after. The database's own zones first, then
    // its other names for them, each kept as it is (the database keeps
    // "Atlantic/Reykjavik" as another name for a zone called after a city
    // a long way off: the reader who asked for Reykjavik gets a clock
    // called Reykjavik).
    std::vector<std::string> same;
    std::vector<std::string> begins;
    auto const consider = [&](std::string_view name, std::string_view zone) {
        std::string const place = folded(last_part(name));
        std::vector<std::string>* into = place == wanted ? &same : (wanted.size() >= 3 && place.starts_with(wanted)) ? &begins : nullptr;
        if (into && std::find(into->begin(), into->end(), zone) == into->end())
            into->push_back(std::string(zone));
    };
    for (std::string const& zone : js::time_zone_database_primary_names())
        consider(zone, zone);
    if (same.empty()) {
        for (js::TimeZoneLink const& link : js::time_zone_links())
            consider(link.alias, link.alias);
    }
    if (same.size() == 1) {
        answer.zone = std::move(same.front());
        return answer;
    }
    if (same.empty() && begins.size() == 1) {
        answer.zone = std::move(begins.front());
        return answer;
    }
    answer.near = same.empty() ? std::move(begins) : std::move(same);
    std::sort(answer.near.begin(), answer.near.end());
    if (answer.near.size() > 6)
        answer.near.resize(6);
    return answer;
}

std::optional<WorldClockTime> world_clock_time(std::string const& zone, std::int64_t unix_seconds, int local_year, int local_month,
    int local_day)
{
    std::shared_ptr<js::TimeZoneData const> const data = js::time_zone_database_load(zone);
    if (!data)
        return std::nullopt;
    std::int64_t const there = unix_seconds + data->local_at(unix_seconds).offset_seconds;
    std::int64_t const day = floor_div(there, 86400);
    std::int64_t const second_of_day = there - day * 86400;
    WorldClockTime time;
    time.hour = static_cast<int>(second_of_day / 3600);
    time.minute = static_cast<int>(second_of_day % 3600 / 60);
    time.day_offset = static_cast<int>(std::clamp<std::int64_t>(day - days_from_civil(local_year, local_month, local_day), -2, 2));
    return time;
}

}
