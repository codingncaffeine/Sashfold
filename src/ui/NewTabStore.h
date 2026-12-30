#pragma once

// What the reader keeps on the new-tab page: the to-do lists, the notes, the
// focus timer and the day being counted down to. It is a file of the profile
// (newtab.json) apart from the settings, which say how the page looks: the
// settings put back as they came leave this as it is. Nothing of it leaves
// the computer.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

struct NewTabContent {
    struct Item {
        std::uint64_t id = 0;
        std::string text;
        bool done = false;
        bool operator==(Item const&) const = default;
    };
    struct List {
        std::string name;
        std::vector<Item> items;
        bool operator==(List const&) const = default;
    };
    std::vector<List> lists { List { "To do", {} } }; // never none
    std::size_t list_shown = 0;
    std::string notes;
    // The day counted down to, "2026-12-31" (empty: none), and what it is.
    std::string countdown_date;
    std::string countdown_name;
    // The timer: a stretch of work, then a break. It stands at `left`
    // seconds, or runs and is over at a moment (seconds since the epoch).
    int focus_minutes = 25;
    int break_minutes = 5;
    bool on_break = false;
    bool running = false;
    std::int64_t ends_at = 0;
    int left = 25 * 60;
    // Hosts the reader does not want among the most visited.
    std::vector<std::string> hidden_sites;

    int timer_whole() const { return (on_break ? break_minutes : focus_minutes) * 60; }
    // How long the timer still has at a moment.
    int timer_left(std::int64_t now) const;
    bool operator==(NewTabContent const&) const = default;
};

class NewTabStore {
public:
    static constexpr std::size_t most_lists = 10;
    static constexpr std::size_t most_items = 100;
    static constexpr std::size_t longest_item = 500; // bytes
    static constexpr std::size_t longest_notes = 100000;

    NewTabContent get() const;

    // One change by the name the page's addresses give it, with its value:
    //   todo-add <text>, todo-done <id> (done, or not after all),
    //   todo-text <id>:<text>, todo-remove <id>, todo-clear done
    //   list-show <n>, list-add <name>, list-name <n>:<name>, list-remove <n>
    //   notes <text>
    //   timer start|pause|reset|skip, timer-focus <minutes>, timer-break <minutes>
    //   countdown-date <yyyy-mm-dd, or nothing>, countdown-name <text>
    //   site-hide <host>, sites-show all
    // Lists are counted from 1. False, with why in words, for one that
    // cannot be made; what is kept is then as it was.
    static bool is_change(std::string_view name);
    bool change(std::string_view name, std::string_view value, std::int64_t now, std::string& why_not);

    // A timer that has run out is turned to what comes after it, which
    // waits to be started. What ended is handed out once, to whoever says so
    // to the reader: true for a stretch of work, false for a break.
    void settle(std::int64_t now);
    std::optional<bool> take_ended();
    // How long until the timer runs out, in seconds; nothing when it stands.
    std::optional<std::int64_t> seconds_left(std::int64_t now) const;

    // The file: its text, and a text read back — false, and nothing
    // changed, for one that is no JSON object. A count that moves with every
    // change, for whoever writes it.
    std::string json() const;
    bool restore(std::string_view json);
    std::uint64_t changes() const;

private:
    mutable std::mutex m_mutex;
    NewTabContent m_content;
    std::uint64_t m_next_id = 1;
    std::optional<bool> m_ended;
    std::uint64_t m_changes = 0;
};

// The days from one date to another ("2026-12-31"), negative for one that is
// past; nothing for a text that is no date.
std::optional<int> days_until(std::string_view date, int year, int month, int day);

}
