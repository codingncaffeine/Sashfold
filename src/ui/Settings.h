#pragma once

// What the reader has set the browser to do: one store for the whole
// program, kept in the profile's settings.json. The file is readable text,
// every setting a key with its value, and stays the source of truth: it is
// read at the start, read again when it is edited while the browser runs,
// and written whole whenever a setting changes here. A key this build does
// not know is kept as it was found, so that a file a later build wrote
// loses nothing by passing through an earlier one. Safe from any thread:
// the window's thread and every page's share the one store.

#include "net/Proxy.h"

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

    // Whether pages are shown light or dark, and whether what moves on them
    // is kept still: as the desktop is set, or as said here.
    enum class Colors { Auto, Light, Dark };
    enum class Motion { Auto, Reduced, Full };
    // The clock on the new-tab page: the time in figures, a clock face
    // with hands, or none.
    enum class NewTabClock { Digital, Analog, None };
    // The picture behind the new-tab page: the theme's own where it has
    // some and Sashfold's otherwise, Sashfold's whatever the theme has, one
    // picture of the reader's, a folder of the reader's that every new tab
    // takes one from at random, a color or two of the reader's, or none (the
    // theme's colors alone).
    enum class NewTabWallpaper { Default, Sashfold, Picture, Folder, Color, None };
    // What requests go through on their way: nothing, what the system is
    // set to (so far: what its proxy variables name, on every system; the
    // desktop's and the operating system's own settings are not read yet),
    // the servers named here, or the one a proxy script picks.
    enum class Proxy { None, System, Manual, Script };

    Startup startup = Startup::Restore;
    // An address, or several with | between them (home_pages()); empty: the
    // new-tab page.
    std::string home_page;
    bool home_button = false; // a Home button on the toolbar, after Reload
    NewTab new_tab = NewTab::Page;
    bool open_tabs_in_front = false; // a tab opened from a link is gone to at once
    bool ctrl_tab_recent = false; // Ctrl+Tab goes through the tabs by when each was last looked at
    std::string downloads_folder; // empty: the desktop's own downloads folder
    bool ask_where_to_save = false; // each file's place and name are asked for
    bool downloads_panel = true; // the toolbar's list of downloads opens by itself when one begins
    bool downloads_status_bar = true; // a bar along the window's foot while files are on their way
    // What moves in a download's bar, there and in the toolbar's list: the
    // "theme"'s own, one of builtin_download_bars() by its id, "file:" and the
    // name of one of the reader's own (ui/DownloadBarLook.h), or "none", a flat
    // line that only fills.
    std::string download_animation = "theme";
    int downloads_at_once = 0; // one of downloads_at_once_choices(); 0: as many as are asked for
    int download_retries = 3; // how often one whose connection was lost is tried again, one of download_retry_choices()
    bool open_pdfs = true; // a PDF is shown in the window; off: it is saved like any file
    int default_zoom = 100; // percent, one of zoom_choices()
    Colors page_colors = Colors::Auto;
    Motion reduced_motion = Motion::Auto;
    // The text of a page that names no font of its own: the kind of face,
    // its size in px (one of font_size_choices()), the size below which no
    // text is drawn (0: none; one of minimum_font_size_choices()), and the
    // family each generic name stands for (empty: the system's).
    std::string font_default = "serif"; // "serif" or "sans-serif"
    int font_size = 16;
    int font_size_minimum = 0;
    std::string font_serif;
    std::string font_sans_serif;
    std::string font_monospace;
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
    bool https_only = false; // every page is asked for over HTTPS, and the reader asked before one is fetched without
    bool keep_certificate_exceptions = false; // a certificate gone on to from its warning is passed in later runs too
    bool clear_history_on_close = false; // what is let go of as the browser closes
    bool clear_cookies_on_close = false; // cookies, and what sites stored
    bool clear_cache_on_close = false;
    bool global_privacy_control = true;
    bool content_blocking = true;
    bool hardware_video_decoding = true;
    bool graphics_card = true; // pages drawn by the graphics card, from the next start
    bool check_for_updates = true;
    // The proxy. Each server is written "host:port", with a scheme in
    // front where it is not the usual kind (http:// for the first two,
    // socks5:// for the last): the one for http addresses, the one for
    // https addresses, and a SOCKS server for whatever has neither. The
    // hosts that go direct all the same, with commas between. And the
    // address of a proxy script (a PAC file).
    Proxy proxy = Proxy::System;
    std::string proxy_http;
    std::string proxy_https;
    std::string proxy_socks;
    std::string proxy_bypass;
    std::string proxy_script;
    // The new-tab page, as its own cog sets it: its clock, whether the
    // time in figures counts twelve hours with AM and PM, the greeting by
    // the hour, and which parts of the date are written under it — the day
    // of the week, the month and day, the year. As a new profile has it,
    // the page is as it always was, but for its wallpaper.
    NewTabClock new_tab_clock = NewTabClock::Digital;
    bool new_tab_clock_12h = false;
    bool new_tab_greeting = true;
    bool new_tab_day = true;
    bool new_tab_date = true;
    bool new_tab_year = false;
    // Its wallpaper: which kind; which of Sashfold's own ("shuffle": a
    // different one for every new tab, else the name of one); the reader's
    // picture; and the reader's folder, whose pictures — the ones that
    // move too: GIF, animated PNG and WebP — are taken at random.
    NewTabWallpaper new_tab_wallpaper = NewTabWallpaper::Default;
    // ("shuffle" takes any of Sashfold's own, "shuffle-<set>" one of that
    // set, wallpaper_sets(); anything else is the name of one.)
    std::string new_tab_wallpaper_sashfold = "shuffle";
    std::string new_tab_wallpaper_picture;
    std::string new_tab_wallpaper_folder;
    // Its clocks for other places (ui/WorldClocks.h): time zones, each
    // with a name of the reader's own, as "Asia/Tokyo=Home|Europe/London".
    std::string new_tab_world_clocks;
    // How its clock is drawn: whether the seconds are shown, which face an
    // analog one has, how large it is, the font family of its figures (empty:
    // the page's) and how heavy they are.
    bool new_tab_clock_seconds = false;
    std::string new_tab_clock_face = "classic"; // "classic", "numerals" or "minimal"
    std::string new_tab_clock_size = "medium"; // "small", "medium", "large" or "huge"
    std::string new_tab_clock_font;
    std::string new_tab_clock_weight = "bold"; // "light", "regular", "medium" or "bold"
    // Its words: their font family (empty: the browser's own sans-serif),
    // their color and that of what is picked out among them ("auto", or
    // #rrggbb), whether they carry a shadow over a wallpaper, the name the
    // greeting ends in, and how the date is written.
    std::string new_tab_font;
    std::string new_tab_text_color = "auto";
    std::string new_tab_accent = "auto";
    bool new_tab_shadow = true;
    std::string new_tab_name;
    std::string new_tab_date_format = "month-first"; // "month-first", "day-first", "numbers-month-first", "numbers-day-first" or "iso"
    // Where on the page they stand: "center", or an edge or a corner, as
    // "top", "bottom-left".
    std::string new_tab_position = "center";
    // The color behind the page where one is the wallpaper: "#rrggbb", or
    // two of them with a comma between, one running into the other. How
    // much a wallpaper is darkened, in percent, and blurred, in px. And how
    // long one taken at random stays: "tab" (every new tab takes another),
    // "hour" or "day".
    std::string new_tab_wallpaper_color = "#1d3557,#457b9d";
    int new_tab_dim = 25;
    int new_tab_blur = 0;
    std::string new_tab_shuffle_every = "tab";
    // A field to search from, and a row of sites to go to: "none", the
    // ones most "visited", or the "bookmarks" bar's.
    bool new_tab_search = false;
    std::string new_tab_shortcuts = "none";
    // Its widgets, in order, by name with commas between
    // (new_tab_widget_names()), which side of the page they are on
    // ("left", "right" or "bottom"), how their cards look ("dark", "light"
    // or "clear"), and the day a week of the calendar begins on ("sunday"
    // or "monday").
    std::string new_tab_widgets;
    std::string new_tab_widgets_at = "left";
    std::string new_tab_widget_look = "dark";
    std::string new_tab_week_start = "sunday";
    // The weather in Celsius or in Fahrenheit; auto: as the reader's first
    // language has it (Fahrenheit for that of the United States).
    std::string new_tab_weather_unit = "auto";

    bool operator==(Settings const&) const = default;
};

// The zoom levels a page can be at, and how long history can be kept, in
// the order they are offered.
std::span<int const> zoom_choices();
std::span<int const> history_day_choices();
std::span<int const> downloads_at_once_choices();
std::span<int const> download_retry_choices();
std::span<int const> font_size_choices();
std::span<int const> minimum_font_size_choices();
// The proxy settings the network is given (net/Proxy.h) for these settings,
// `system` being what the system itself is set to. Servers named by hand
// that cannot be read are left out.
net::ProxyConfig proxy_config_of(Settings const& settings, net::ProxyConfig const& system);
// Whether a setting is one the new-tab page's own cog may change (its key
// begins "new-tab-"): that page is let change these, and no other.
bool is_new_tab_setting(std::string_view key);
// The new-tab page's settings as a new profile has them, the others as they
// are; the clocks for other places are kept, being a list the reader made.
void restore_new_tab_look(Settings& settings);
// The widgets the new-tab page has, by name; and those a setting's text
// names, in its order, each once.
std::span<std::string_view const> new_tab_widget_names();
std::vector<std::string> new_tab_widgets_of(std::string_view setting);
// The home pages a setting's text names, in order: the addresses between
// its | signs, none of them empty.
std::vector<std::string> home_pages(std::string_view home_page);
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
