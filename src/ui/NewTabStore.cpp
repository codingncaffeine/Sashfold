#include "ui/NewTabStore.h"

#include "core/Json.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>

namespace sashfold::ui {

namespace {

constexpr std::array<std::string_view, 16> changes_known { "todo-add", "todo-done", "todo-text", "todo-remove", "todo-clear", "list-show", "list-add",
    "list-name", "list-remove", "notes", "timer", "timer-focus", "timer-break", "countdown-date", "countdown-name", "site-hide" };

std::string trimmed(std::string_view text)
{
    auto const blank = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    while (!text.empty() && blank(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && blank(text.back()))
        text.remove_suffix(1);
    return std::string(text);
}

// One line of at most so many bytes, cut between characters.
std::string line_of(std::string_view text, std::size_t longest)
{
    std::string line = trimmed(text);
    for (char& c : line)
        c = static_cast<unsigned char>(c) < 0x20 || c == 0x7f ? ' ' : c;
    if (line.size() > longest) {
        std::size_t end = longest;
        while (end > 0 && (static_cast<unsigned char>(line[end]) & 0xC0) == 0x80)
            --end;
        line.resize(end);
    }
    return line;
}

std::optional<std::uint64_t> number_of(std::string_view text)
{
    if (text.empty() || text.size() > 18)
        return std::nullopt;
    std::uint64_t value = 0;
    for (char const c : text) {
        if (c < '0' || c > '9')
            return std::nullopt;
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return value;
}

std::optional<std::chrono::sys_days> date_of(std::string_view text)
{
    if (text.size() != 10 || text[4] != '-' || text[7] != '-')
        return std::nullopt;
    auto const year = number_of(text.substr(0, 4));
    auto const month = number_of(text.substr(5, 2));
    auto const day = number_of(text.substr(8, 2));
    if (!year || !month || !day)
        return std::nullopt;
    std::chrono::year_month_day const date { std::chrono::year(static_cast<int>(*year)), std::chrono::month(static_cast<unsigned>(*month)),
        std::chrono::day(static_cast<unsigned>(*day)) };
    return date.ok() ? std::optional(std::chrono::sys_days(date)) : std::nullopt;
}

std::string json_text(std::string_view text)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out = "\"";
    for (unsigned char const c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20) {
            out += "\\u00";
            out += digits[c >> 4];
            out += digits[c & 15];
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

std::string text_in(JsonValue const& object, std::string_view key)
{
    JsonValue const* const value = object.get(key);
    return value && value->is_string() ? value->as_string() : std::string();
}

std::optional<std::int64_t> whole_in(JsonValue const& object, std::string_view key, std::int64_t least, std::int64_t most)
{
    JsonValue const* const value = object.get(key);
    if (!value || !value->is_number() || !(value->as_number() >= static_cast<double>(least)) || !(value->as_number() <= static_cast<double>(most)))
        return std::nullopt;
    return static_cast<std::int64_t>(std::llround(value->as_number()));
}

bool truth_in(JsonValue const& object, std::string_view key)
{
    JsonValue const* const value = object.get(key);
    return value && value->is_bool() && value->as_bool();
}

constexpr std::int64_t latest_moment = 253402300799; // the end of the year 9999

} // namespace

int NewTabContent::timer_left(std::int64_t now) const
{
    return running ? static_cast<int>(std::clamp<std::int64_t>(ends_at - now, 0, timer_whole())) : left;
}

NewTabContent NewTabStore::get() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_content;
}

bool NewTabStore::is_change(std::string_view name)
{
    return name == "sites-show" || std::ranges::find(changes_known, name) != changes_known.end();
}

bool NewTabStore::change(std::string_view name, std::string_view value, std::int64_t now, std::string& why_not)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    NewTabContent made = m_content;
    NewTabContent::List& list = made.lists[made.list_shown];
    auto const refuse = [&why_not](std::string_view words) {
        why_not = words;
        return false;
    };
    // "<n>:<text>"
    std::size_t const colon = value.find(':');
    std::optional<std::uint64_t> const number = number_of(value.substr(0, colon));
    std::string_view const after = colon == std::string_view::npos ? std::string_view() : value.substr(colon + 1);
    auto const item = std::ranges::find(list.items, number.value_or(0), &NewTabContent::Item::id);
    bool const of_list = number && *number >= 1 && *number <= made.lists.size();

    if (name == "todo-add") {
        std::string text = line_of(value, longest_item);
        if (text.empty())
            return true;
        if (list.items.size() >= most_items)
            return refuse("A list holds 100 items at most. Clear the ones that are done to add more.");
        list.items.push_back({ m_next_id++, std::move(text), false });
    } else if (name == "todo-done") {
        if (item != list.items.end())
            item->done = !item->done;
    } else if (name == "todo-text") {
        std::string text = line_of(after, longest_item);
        if (item != list.items.end()) {
            if (text.empty())
                list.items.erase(item);
            else
                item->text = std::move(text);
        }
    } else if (name == "todo-remove") {
        if (item != list.items.end())
            list.items.erase(item);
    } else if (name == "todo-clear") {
        std::erase_if(list.items, [](NewTabContent::Item const& one) { return one.done; });
    } else if (name == "list-show") {
        if (of_list)
            made.list_shown = static_cast<std::size_t>(*number - 1);
    } else if (name == "list-add") {
        std::string called = line_of(value, 60);
        if (called.empty())
            return refuse("Give the new list a name.");
        if (made.lists.size() >= most_lists)
            return refuse("Ten lists at most. Remove one to add another.");
        made.lists.push_back({ std::move(called), {} });
        made.list_shown = made.lists.size() - 1;
    } else if (name == "list-name") {
        std::string called = line_of(after, 60);
        if (of_list && !called.empty())
            made.lists[static_cast<std::size_t>(*number - 1)].name = std::move(called);
    } else if (name == "list-remove") {
        if (of_list) {
            made.lists.erase(made.lists.begin() + static_cast<std::ptrdiff_t>(*number - 1));
            if (made.lists.empty())
                made.lists.push_back({ "To do", {} });
            if (made.list_shown >= *number || made.list_shown >= made.lists.size())
                made.list_shown = made.list_shown == 0 ? 0 : made.list_shown - 1;
        }
    } else if (name == "notes") {
        if (value.size() > longest_notes)
            return refuse("The notes are too long to keep.");
        made.notes = std::string(value);
    } else if (name == "timer") {
        if (value == "start" && !made.running) {
            if (made.left <= 0)
                made.left = made.timer_whole();
            made.running = true;
            made.ends_at = now + made.left;
        } else if (value == "pause" && made.running) {
            made.left = made.timer_left(now);
            made.running = false;
        } else if (value == "reset" || value == "skip") {
            made.on_break = value == "skip" ? !made.on_break : made.on_break;
            made.running = false;
            made.left = made.timer_whole();
        }
        if (!made.running)
            made.ends_at = 0;
    } else if (name == "timer-focus" || name == "timer-break") {
        std::optional<std::uint64_t> const minutes = number_of(trimmed(value));
        if (!minutes || *minutes < 1 || *minutes > 180)
            return refuse("The timer runs for 1 to 180 minutes.");
        bool const of_break = name == "timer-break";
        // (One that has not begun takes the new length at once; one that is
        // under way finishes as it was started.)
        bool const fresh = !made.running && made.left == made.timer_whole();
        (of_break ? made.break_minutes : made.focus_minutes) = static_cast<int>(*minutes);
        if (fresh)
            made.left = made.timer_whole();
        else if (!made.running)
            made.left = std::min(made.left, made.timer_whole());
    } else if (name == "countdown-date") {
        std::string date = trimmed(value);
        if (!date.empty() && !date_of(date))
            return refuse("That is not a date. Write it as year-month-day, such as 2027-06-30.");
        made.countdown_date = std::move(date);
    } else if (name == "countdown-name") {
        made.countdown_name = line_of(value, 80);
    } else if (name == "site-hide") {
        std::string host = line_of(value, 255);
        if (!host.empty() && std::ranges::find(made.hidden_sites, host) == made.hidden_sites.end())
            made.hidden_sites.push_back(std::move(host));
        if (made.hidden_sites.size() > 200)
            made.hidden_sites.erase(made.hidden_sites.begin());
    } else if (name == "sites-show") {
        made.hidden_sites.clear();
    } else {
        return refuse("There is no such change.");
    }
    if (!(made == m_content)) {
        m_content = std::move(made);
        ++m_changes;
    }
    return true;
}

void NewTabStore::settle(std::int64_t now)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (!m_content.running || m_content.ends_at > now)
        return;
    m_ended = !m_content.on_break;
    m_content.on_break = !m_content.on_break;
    m_content.running = false;
    m_content.ends_at = 0;
    m_content.left = m_content.timer_whole();
    ++m_changes;
}

std::optional<bool> NewTabStore::take_ended()
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return std::exchange(m_ended, std::nullopt);
}

std::optional<std::int64_t> NewTabStore::seconds_left(std::int64_t now) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (!m_content.running)
        return std::nullopt;
    return std::max<std::int64_t>(0, m_content.ends_at - now);
}

std::string NewTabStore::json() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::string out = "{\n  \"version\": 1,\n  \"lists\": [";
    for (std::size_t i = 0; i < m_content.lists.size(); ++i) {
        NewTabContent::List const& list = m_content.lists[i];
        out += std::string(i == 0 ? "" : ",") + "\n    { \"name\": " + json_text(list.name) + ", \"items\": [";
        for (std::size_t j = 0; j < list.items.size(); ++j) {
            out += std::string(j == 0 ? "" : ",") + "\n      { \"text\": " + json_text(list.items[j].text) + ", \"done\": "
                + (list.items[j].done ? "true" : "false") + " }";
        }
        out += "] }";
    }
    out += "],\n  \"list-shown\": " + std::to_string(m_content.list_shown) + ",\n  \"notes\": " + json_text(m_content.notes) + ",\n  \"countdown\": { \"date\": "
        + json_text(m_content.countdown_date) + ", \"name\": " + json_text(m_content.countdown_name) + " },\n  \"timer\": { \"focus-minutes\": "
        + std::to_string(m_content.focus_minutes) + ", \"break-minutes\": " + std::to_string(m_content.break_minutes) + ", \"on-break\": "
        + (m_content.on_break ? "true" : "false") + ", \"running\": " + (m_content.running ? "true" : "false") + ", \"ends-at\": "
        + std::to_string(m_content.ends_at) + ", \"left\": " + std::to_string(m_content.left) + " },\n  \"hidden-sites\": [";
    for (std::size_t i = 0; i < m_content.hidden_sites.size(); ++i)
        out += (i == 0 ? "" : ", ") + json_text(m_content.hidden_sites[i]);
    return out + "]\n}\n";
}

bool NewTabStore::restore(std::string_view json)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    if (!root || !root->is_object())
        return false;
    std::lock_guard<std::mutex> const lock(m_mutex);
    NewTabContent read;
    std::uint64_t next = 1;
    if (JsonValue const* const lists = root->get("lists"); lists && lists->is_array() && !lists->as_array().empty()) {
        read.lists.clear();
        for (JsonValue const& one : lists->as_array()) {
            if (!one.is_object() || read.lists.size() >= most_lists)
                continue;
            NewTabContent::List list { line_of(text_in(one, "name"), 60), {} };
            if (list.name.empty())
                list.name = "To do";
            if (JsonValue const* const items = one.get("items"); items && items->is_array()) {
                for (JsonValue const& kept : items->as_array()) {
                    if (!kept.is_object() || list.items.size() >= most_items)
                        continue;
                    if (std::string text = line_of(text_in(kept, "text"), longest_item); !text.empty())
                        list.items.push_back({ next++, std::move(text), truth_in(kept, "done") });
                }
            }
            read.lists.push_back(std::move(list));
        }
        if (read.lists.empty())
            read.lists.push_back({ "To do", {} });
    }
    read.list_shown = static_cast<std::size_t>(whole_in(*root, "list-shown", 0, static_cast<std::int64_t>(read.lists.size()) - 1).value_or(0));
    read.notes = text_in(*root, "notes").substr(0, longest_notes);
    if (JsonValue const* const countdown = root->get("countdown"); countdown && countdown->is_object()) {
        if (std::string date = text_in(*countdown, "date"); date_of(date))
            read.countdown_date = std::move(date);
        read.countdown_name = line_of(text_in(*countdown, "name"), 80);
    }
    if (JsonValue const* const timer = root->get("timer"); timer && timer->is_object()) {
        read.focus_minutes = static_cast<int>(whole_in(*timer, "focus-minutes", 1, 180).value_or(read.focus_minutes));
        read.break_minutes = static_cast<int>(whole_in(*timer, "break-minutes", 1, 180).value_or(read.break_minutes));
        read.on_break = truth_in(*timer, "on-break");
        read.left = static_cast<int>(whole_in(*timer, "left", 0, read.timer_whole()).value_or(read.timer_whole()));
        read.ends_at = whole_in(*timer, "ends-at", 1, latest_moment).value_or(0);
        read.running = truth_in(*timer, "running") && read.ends_at != 0;
        if (!read.running)
            read.ends_at = 0;
    }
    if (JsonValue const* const hidden = root->get("hidden-sites"); hidden && hidden->is_array()) {
        for (JsonValue const& host : hidden->as_array()) {
            if (host.is_string() && read.hidden_sites.size() < 200)
                read.hidden_sites.push_back(line_of(host.as_string(), 255));
        }
    }
    m_content = std::move(read);
    m_next_id = next;
    m_ended.reset();
    ++m_changes;
    return true;
}

std::uint64_t NewTabStore::changes() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_changes;
}

std::optional<int> days_until(std::string_view date, int year, int month, int day)
{
    std::optional<std::chrono::sys_days> const then = date_of(date);
    std::chrono::year_month_day const today { std::chrono::year(year), std::chrono::month(static_cast<unsigned>(month)),
        std::chrono::day(static_cast<unsigned>(day)) };
    if (!then || !today.ok())
        return std::nullopt;
    return static_cast<int>((*then - std::chrono::sys_days(today)).count());
}

}
