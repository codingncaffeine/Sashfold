#pragma once

// What the reader has set the browser to do: one store for the whole
// program, kept in the profile's settings.json. The file is readable text,
// every setting a key with its value, and stays the source of truth: it is
// read at the start, read again when it is edited while the browser runs,
// and written whole whenever a setting changes here. A key this build does
// not know is kept as it was found, so that a file a later build wrote
// loses nothing by passing through an earlier one. Safe from any thread:
// the window's thread and every page's share the one store.

#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::ui {

struct Settings {
    // What a start opens: the tabs the last run ended with, the home page,
    // or the new-tab page.
    enum class Startup { Restore, Home, NewTab };
    // What a new tab opens on: the new-tab page, the home page, or nothing.
    enum class NewTab { Page, Home, Blank };

    Startup startup = Startup::Restore;
    std::string home_page; // an address; empty: the new-tab page
    NewTab new_tab = NewTab::Page;
    std::string downloads_folder; // empty: the desktop's own downloads folder
    int default_zoom = 100; // percent, one of zoom_choices()
    std::string languages; // the languages pages are asked for, the likeliest first ("de-DE, de, en"); empty: the system's
    std::string theme; // a theme's file; empty: the one the build ships
    std::string search_name; // the engine words go to; empty with its address: none chosen
    std::string search_url;
    bool suggest_history = true; // what the address bar offers as the reader types
    bool suggest_bookmarks = true;
    bool suggest_tabs = true;
    bool complete_addresses = true; // the likeliest address written out, selected
    bool preconnect = true; // a connection opened to an address as it is offered
    int history_days = 90; // how long a visit is kept, one of history_day_choices(); 0: none is
    bool clear_history_on_close = false; // what is let go of as the browser closes
    bool clear_cookies_on_close = false; // cookies, and what sites stored
    bool clear_cache_on_close = false;
    bool global_privacy_control = true;
    bool content_blocking = true;
    bool hardware_video_decoding = true;
    bool graphics_card = true; // pages drawn by the graphics card, from the next start
    bool check_for_updates = true;

    bool operator==(Settings const&) const = default;
};

// The zoom levels a page can be at, and how long history can be kept, in
// the order they are offered.
std::span<int const> zoom_choices();
std::span<int const> history_day_choices();
// "90 days", "1 year", "Do not keep history".
std::string history_days_words(int days);

// One setting changed by its key in the file and a value as text — what the
// settings page's address carries: "on"/"off" for a switch, a name for a
// choice, a number, an address, a path. False, with why in words, for a
// key that is none or a value the setting cannot have; `settings` is then
// as it was.
bool set_setting(Settings& settings, std::string_view key, std::string_view value, std::string& why_not);
// A setting's value as that text.
std::optional<std::string> setting_text(Settings const& settings, std::string_view key);
// Every key, in the file's order.
std::span<std::string_view const> setting_keys();

// The file's text for some settings, `others` being the members of the file
// that are not settings of this build's, each with its JSON as it stood.
std::string settings_json(Settings const& settings, std::span<std::pair<std::string, std::string> const> others = {});
// The settings a file's text holds: each key that is there and has a value
// it can have, the others as a new profile has them. Nothing for a text
// that is no JSON object. `others` takes what else the object holds.
std::optional<Settings> parse_settings(std::string_view json, std::vector<std::pair<std::string, std::string>>* others = nullptr);

class SettingsStore {
public:
    Settings get() const;
    // False when they are what the store holds already.
    bool set(Settings const& settings);
    // One key set (set_setting); the count moves when it changed anything.
    bool set_value(std::string_view key, std::string_view value, std::string& why_not);
    // The file: its text now, and a text read back — false, and nothing
    // changed, for one that is no JSON object.
    std::string json() const;
    bool restore(std::string_view json);
    // Moves with every change: for whoever keeps the file, and whoever acts
    // on what it says.
    std::uint64_t changes() const;

private:
    mutable std::mutex m_mutex;
    Settings m_settings;
    std::vector<std::pair<std::string, std::string>> m_others;
    std::uint64_t m_changes = 0;
};

}
