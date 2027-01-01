#include "ui/Settings.h"

#include "ui/WorldClocks.h"

#include "core/Json.h"
#include "net/Http.h"
#include "ui/DownloadBarLook.h"
#include "ui/Search.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace sashfold::ui {

namespace {

constexpr std::array<int, 17> zoom_levels { 25, 33, 50, 67, 75, 80, 90, 100, 110, 125, 150, 175, 200, 250, 300, 400, 500 };
constexpr std::array<int, 6> day_choices { 7, 30, 90, 365, 730, 0 };
constexpr std::array<int, 6> at_once_choices { 0, 1, 2, 3, 5, 10 };
constexpr std::array<int, 5> retry_choices { 0, 1, 3, 5, 10 };

// The keys, in the order the file is written in: what a start opens first,
// then what the reader sees, searches with and is protected by.
constexpr std::array<int, 16> font_sizes { 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 20, 22, 24, 28, 32, 40 };
constexpr std::array<int, 13> minimum_font_sizes { 0, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 20, 24 };

constexpr std::array<std::string_view, 82> keys {
    "startup",
    "home-page",
    "home-button",
    "new-tab",
    "open-tabs-in-front",
    "ctrl-tab-recent",
    "downloads-folder",
    "ask-where-to-save",
    "downloads-panel",
    "downloads-status-bar",
    "download-animation",
    "downloads-at-once",
    "download-retries",
    "open-pdfs",
    "default-zoom",
    "page-colors",
    "reduced-motion",
    "font-default",
    "font-size",
    "font-size-minimum",
    "font-serif",
    "font-sans-serif",
    "font-monospace",
    "languages",
    "theme",
    "search",
    "suggest-history",
    "suggest-bookmarks",
    "suggest-tabs",
    "complete-addresses",
    "preconnect",
    "history-days",
    "clear-history-on-close",
    "clear-cookies-on-close",
    "clear-cache-on-close",
    "https-only",
    "keep-certificate-exceptions",
    "global-privacy-control",
    "content-blocking",
    "hardware-video-decoding",
    "graphics-card",
    "check-for-updates",
    "proxy",
    "proxy-http",
    "proxy-https",
    "proxy-socks",
    "proxy-bypass",
    "proxy-script",
    "new-tab-clock",
    "new-tab-clock-12h",
    "new-tab-greeting",
    "new-tab-day",
    "new-tab-date",
    "new-tab-year",
    "new-tab-wallpaper",
    "new-tab-wallpaper-sashfold",
    "new-tab-wallpaper-picture",
    "new-tab-wallpaper-folder",
    "new-tab-world-clocks",
    "new-tab-clock-seconds",
    "new-tab-clock-face",
    "new-tab-clock-size",
    "new-tab-clock-font",
    "new-tab-clock-weight",
    "new-tab-font",
    "new-tab-text-color",
    "new-tab-accent",
    "new-tab-shadow",
    "new-tab-name",
    "new-tab-date-format",
    "new-tab-position",
    "new-tab-wallpaper-color",
    "new-tab-dim",
    "new-tab-blur",
    "new-tab-shuffle-every",
    "new-tab-search",
    "new-tab-shortcuts",
    "new-tab-widgets",
    "new-tab-widgets-at",
    "new-tab-widget-look",
    "new-tab-week-start",
    "new-tab-weather-unit",
};

constexpr std::array<std::string_view, 6> widget_names { "todo", "notes", "timer", "calendar", "countdown", "weather" };

std::string trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r'))
        text.remove_suffix(1);
    return std::string(text);
}

std::string quoted(std::string_view text)
{
    std::string out = "\"";
    for (char const ch : text) {
        auto const c = static_cast<unsigned char>(ch);
        if (c == '"')
            out += "\\\"";
        else if (c == '\\')
            out += "\\\\";
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else if (c == '\t')
            out += "\\t";
        else if (c < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(c));
            out += buffer;
        } else {
            out += ch;
        }
    }
    return out + "\"";
}

// A value read from the file, written as JSON again: what keeps a member
// this build does not know.
std::string written(JsonValue const& value)
{
    switch (value.type()) {
    case JsonValue::Type::Null:
        return "null";
    case JsonValue::Type::Bool:
        return value.as_bool() ? "true" : "false";
    case JsonValue::Type::Number: {
        double const number = value.as_number();
        if (!std::isfinite(number))
            return "null";
        char text[40];
        if (number == std::floor(number) && std::fabs(number) < 9.0e15)
            std::snprintf(text, sizeof text, "%.0f", number);
        else
            std::snprintf(text, sizeof text, "%.17g", number);
        return text;
    }
    case JsonValue::Type::String:
        return quoted(value.as_string());
    case JsonValue::Type::Array: {
        std::string out = "[";
        for (JsonValue const& item : value.as_array())
            out += (out.size() > 1 ? ", " : "") + written(item);
        return out + "]";
    }
    case JsonValue::Type::Object: {
        std::string out = "{";
        for (auto const& [name, member] : value.as_object())
            out += (out.size() > 1 ? ", " : " ") + quoted(name) + ": " + written(member);
        return out + (out.size() > 1 ? " }" : "}");
    }
    }
    return "null";
}

struct Switch {
    std::string_view key;
    bool Settings::* member;
};
constexpr std::array<Switch, 30> switches { {
    { "home-button", &Settings::home_button },
    { "open-tabs-in-front", &Settings::open_tabs_in_front },
    { "ctrl-tab-recent", &Settings::ctrl_tab_recent },
    { "ask-where-to-save", &Settings::ask_where_to_save },
    { "downloads-panel", &Settings::downloads_panel },
    { "downloads-status-bar", &Settings::downloads_status_bar },
    { "open-pdfs", &Settings::open_pdfs },
    { "https-only", &Settings::https_only },
    { "keep-certificate-exceptions", &Settings::keep_certificate_exceptions },
    { "clear-history-on-close", &Settings::clear_history_on_close },
    { "clear-cookies-on-close", &Settings::clear_cookies_on_close },
    { "clear-cache-on-close", &Settings::clear_cache_on_close },
    { "suggest-history", &Settings::suggest_history },
    { "suggest-bookmarks", &Settings::suggest_bookmarks },
    { "suggest-tabs", &Settings::suggest_tabs },
    { "complete-addresses", &Settings::complete_addresses },
    { "preconnect", &Settings::preconnect },
    { "global-privacy-control", &Settings::global_privacy_control },
    { "content-blocking", &Settings::content_blocking },
    { "hardware-video-decoding", &Settings::hardware_video_decoding },
    { "graphics-card", &Settings::graphics_card },
    { "check-for-updates", &Settings::check_for_updates },
    { "new-tab-clock-12h", &Settings::new_tab_clock_12h },
    { "new-tab-greeting", &Settings::new_tab_greeting },
    { "new-tab-day", &Settings::new_tab_day },
    { "new-tab-date", &Settings::new_tab_date },
    { "new-tab-year", &Settings::new_tab_year },
    { "new-tab-clock-seconds", &Settings::new_tab_clock_seconds },
    { "new-tab-shadow", &Settings::new_tab_shadow },
    { "new-tab-search", &Settings::new_tab_search },
} };

bool Settings::* switch_of(std::string_view key)
{
    for (Switch const& known : switches) {
        if (known.key == key)
            return known.member;
    }
    return nullptr;
}

std::string_view startup_name(Settings::Startup startup)
{
    return startup == Settings::Startup::Home ? "home" : startup == Settings::Startup::NewTab ? "new-tab" : "restore";
}

std::string_view new_tab_name(Settings::NewTab new_tab)
{
    return new_tab == Settings::NewTab::Home ? "home" : new_tab == Settings::NewTab::Blank ? "blank" : "new-tab";
}

std::optional<int> whole_number(std::string_view text)
{
    if (text.empty() || text.size() > 6)
        return std::nullopt;
    int value = 0;
    for (char const c : text) {
        if (c < '0' || c > '9')
            return std::nullopt;
        value = value * 10 + (c - '0');
    }
    return value;
}

// The settings written to the file as numbers.
bool is_number_key(std::string_view key)
{
    return key == "default-zoom" || key == "history-days" || key == "font-size" || key == "font-size-minimum" || key == "new-tab-dim"
        || key == "new-tab-blur" || key == "downloads-at-once" || key == "download-retries";
}

// The settings that are one word of a few.
struct Words {
    std::string_view key;
    std::string Settings::* member;
    std::array<std::string_view, 9> words; // the empty ones are none
    std::string_view why_not;
};
constexpr std::array words_of_settings {
    Words { "new-tab-clock-face", &Settings::new_tab_clock_face, { "classic", "numerals", "minimal" },
        "The new-tab page's clock face is classic, has numerals, or is minimal." },
    Words { "new-tab-clock-size", &Settings::new_tab_clock_size, { "small", "medium", "large", "huge" },
        "The new-tab page's clock is small, medium, large or huge." },
    Words { "new-tab-clock-weight", &Settings::new_tab_clock_weight, { "light", "regular", "medium", "bold" },
        "The new-tab page's clock is light, regular, medium or bold." },
    Words { "new-tab-date-format", &Settings::new_tab_date_format,
        { "month-first", "day-first", "numbers-month-first", "numbers-day-first", "iso" },
        "The new-tab page has no such way to write the date." },
    Words { "new-tab-position", &Settings::new_tab_position,
        { "center", "top", "bottom", "left", "right", "top-left", "top-right", "bottom-left", "bottom-right" },
        "The new-tab page's clock stands in the middle, at an edge or in a corner." },
    Words { "new-tab-shuffle-every", &Settings::new_tab_shuffle_every, { "tab", "hour", "day" },
        "A wallpaper taken at random changes with every tab, every hour or every day." },
    Words { "new-tab-shortcuts", &Settings::new_tab_shortcuts, { "none", "visited", "bookmarks" },
        "The new-tab page's shortcuts are the sites most visited, the bookmarks bar's, or none." },
    Words { "new-tab-widgets-at", &Settings::new_tab_widgets_at, { "left", "right", "bottom" },
        "The new-tab page's widgets are on its left, on its right or at its bottom." },
    Words { "new-tab-widget-look", &Settings::new_tab_widget_look, { "dark", "light", "clear" },
        "The new-tab page's widgets are dark, light or clear." },
    Words { "new-tab-week-start", &Settings::new_tab_week_start, { "sunday", "monday" }, "A week begins on Sunday or on Monday." },
    Words { "new-tab-weather-unit", &Settings::new_tab_weather_unit, { "auto", "celsius", "fahrenheit" }, "The weather is in Celsius, in Fahrenheit, or as your language has it." },
};

Words const* words_of(std::string_view key)
{
    auto const found = std::ranges::find(words_of_settings, key, &Words::key);
    return found == words_of_settings.end() ? nullptr : &*found;
}

// "#rrggbb", in small letters; nothing for a text that is no such color.
std::optional<std::string> color_text(std::string_view text)
{
    std::string color = trimmed(text);
    for (char& c : color)
        c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    bool const good = color.size() == 7 && color[0] == '#'
        && std::ranges::all_of(color.substr(1), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
    return good ? std::optional(std::move(color)) : std::nullopt;
}

bool has_control_or_space(std::string_view text, bool spaces_too)
{
    return std::any_of(text.begin(), text.end(), [spaces_too](char const c) {
        auto const byte = static_cast<unsigned char>(c);
        return byte < 0x20 || byte == 0x7f || (spaces_too && byte == ' ');
    });
}

}

std::span<int const> zoom_choices() { return zoom_levels; }
std::span<int const> history_day_choices() { return day_choices; }
std::span<int const> downloads_at_once_choices() { return at_once_choices; }
std::span<int const> download_retry_choices() { return retry_choices; }
std::span<int const> font_size_choices() { return font_sizes; }
std::span<int const> minimum_font_size_choices() { return minimum_font_sizes; }

bool is_new_tab_setting(std::string_view key)
{
    return key.starts_with("new-tab-") && std::ranges::find(keys, key) != keys.end();
}

std::span<std::string_view const> new_tab_widget_names() { return widget_names; }

std::vector<std::string> new_tab_widgets_of(std::string_view setting)
{
    std::vector<std::string> named;
    while (!setting.empty()) {
        std::size_t const comma = setting.find(',');
        std::string_view const one = setting.substr(0, comma);
        if (std::ranges::find(widget_names, one) != widget_names.end() && std::ranges::find(named, one) == named.end())
            named.emplace_back(one);
        setting = comma == std::string_view::npos ? std::string_view() : setting.substr(comma + 1);
    }
    return named;
}

void restore_new_tab_look(Settings& settings)
{
    static Settings const fresh;
    std::string unused;
    for (std::string_view const key : keys) {
        if (is_new_tab_setting(key) && key != "new-tab-world-clocks")
            set_setting(settings, key, *setting_text(fresh, key), unused);
    }
}

net::ProxyConfig proxy_config_of(Settings const& settings, net::ProxyConfig const& system)
{
    net::ProxyConfig config;
    switch (settings.proxy) {
    case Settings::Proxy::None:
        break;
    case Settings::Proxy::System:
        config = system;
        break;
    case Settings::Proxy::Manual: {
        auto const server = [](std::string const& text, net::ProxyServer::Kind unsaid) -> std::optional<net::ProxyServer> {
            std::optional<net::ProxyServer> parsed = text.empty() ? std::nullopt : net::parse_proxy_address(text, unsaid);
            if (parsed && parsed->direct())
                parsed.reset();
            return parsed;
        };
        config.http = server(settings.proxy_http, net::ProxyServer::Kind::Http);
        config.https = server(settings.proxy_https, net::ProxyServer::Kind::Http);
        config.fallback = server(settings.proxy_socks, net::ProxyServer::Kind::Socks5);
        if (config.http || config.https || config.fallback)
            config.mode = net::ProxyConfig::Mode::Manual;
        std::string_view rest = settings.proxy_bypass;
        while (!rest.empty()) {
            std::size_t const end = std::min(rest.find_first_of(",;\n"), rest.size());
            std::string one = trimmed(rest.substr(0, end));
            if (!one.empty())
                config.bypass.push_back(std::move(one));
            rest.remove_prefix(std::min(end + 1, rest.size()));
        }
        break;
    }
    case Settings::Proxy::Script:
        if (!settings.proxy_script.empty()) {
            config.mode = net::ProxyConfig::Mode::Script;
            config.script_url = settings.proxy_script;
        }
        break;
    }
    return config;
}

std::vector<std::string> home_pages(std::string_view home_page)
{
    std::vector<std::string> out;
    while (!home_page.empty()) {
        std::size_t const bar = home_page.find('|');
        std::string one = trimmed(home_page.substr(0, bar));
        if (!one.empty())
            out.push_back(std::move(one));
        home_page = bar == std::string_view::npos ? std::string_view() : home_page.substr(bar + 1);
    }
    return out;
}
std::span<std::string_view const> setting_keys() { return keys; }

std::string history_days_words(int days)
{
    if (days <= 0)
        return "Do not keep history";
    if (days == 7)
        return "1 week";
    if (days % 365 == 0)
        return days == 365 ? "1 year" : std::to_string(days / 365) + " years";
    return std::to_string(days) + " days";
}

bool set_setting(Settings& settings, std::string_view key, std::string_view value, std::string& why_not)
{
    if (bool Settings::* const member = switch_of(key)) {
        if (value != "on" && value != "off") {
            why_not = "That setting is on or off.";
            return false;
        }
        settings.*member = value == "on";
        return true;
    }
    if (key == "startup") {
        if (value != "restore" && value != "home" && value != "new-tab") {
            why_not = "A start opens the tabs from last time, the home page or the new-tab page.";
            return false;
        }
        settings.startup = value == "home" ? Settings::Startup::Home : value == "new-tab" ? Settings::Startup::NewTab : Settings::Startup::Restore;
        return true;
    }
    if (key == "new-tab") {
        if (value != "new-tab" && value != "home" && value != "blank") {
            why_not = "A new tab opens on the new-tab page, the home page or a blank page.";
            return false;
        }
        settings.new_tab = value == "home" ? Settings::NewTab::Home : value == "blank" ? Settings::NewTab::Blank : Settings::NewTab::Page;
        return true;
    }
    if (key == "home-page") {
        // One address, or several with | between: kept as they are named,
        // one | between each two.
        std::string address;
        for (std::string const& one : home_pages(value)) {
            if (has_control_or_space(one, true)) {
                why_not = "That is not an address a home page can have.";
                return false;
            }
            address += (address.empty() ? "" : "|") + one;
        }
        if (address.size() > 4000 || home_pages(address).size() > 20) {
            why_not = "Up to twenty home pages can be set.";
            return false;
        }
        settings.home_page = std::move(address);
        return true;
    }
    if (key == "downloads-folder") {
        std::string folder = trimmed(value);
        if (folder.size() > 4000 || has_control_or_space(folder, false)) {
            why_not = "That is not a folder's path.";
            return false;
        }
        settings.downloads_folder = std::move(folder);
        return true;
    }
    if (key == "default-zoom") {
        std::optional<int> const percent = whole_number(value);
        if (!percent || std::find(zoom_levels.begin(), zoom_levels.end(), *percent) == zoom_levels.end()) {
            why_not = "Pages can start at one of the zoom levels listed, from 25% to 500%.";
            return false;
        }
        settings.default_zoom = *percent;
        return true;
    }
    if (key == "downloads-at-once" || key == "download-retries") {
        bool const at_once = key == "downloads-at-once";
        std::span<int const> const offered = at_once ? downloads_at_once_choices() : download_retry_choices();
        std::optional<int> const count = whole_number(value);
        if (!count || std::find(offered.begin(), offered.end(), *count) == offered.end()) {
            why_not = at_once ? "The number of downloads at once can be one of those listed." : "A download can be retried as often as one of the numbers listed.";
            return false;
        }
        (at_once ? settings.downloads_at_once : settings.download_retries) = *count;
        return true;
    }
    if (key == "history-days") {
        std::optional<int> const days = whole_number(value);
        if (!days || std::find(day_choices.begin(), day_choices.end(), *days) == day_choices.end()) {
            why_not = "History can be kept for one of the lengths of time listed.";
            return false;
        }
        settings.history_days = *days;
        return true;
    }
    if (key == "font-size") {
        std::optional<int> const size = whole_number(value);
        if (!size || std::find(font_sizes.begin(), font_sizes.end(), *size) == font_sizes.end()) {
            why_not = "Text can start at one of the sizes listed, from 9 to 40.";
            return false;
        }
        settings.font_size = *size;
        return true;
    }
    if (key == "font-size-minimum") {
        std::optional<int> const size = whole_number(value);
        if (!size || std::find(minimum_font_sizes.begin(), minimum_font_sizes.end(), *size) == minimum_font_sizes.end()) {
            why_not = "The smallest text can be one of the sizes listed, or have no limit.";
            return false;
        }
        settings.font_size_minimum = *size;
        return true;
    }
    if (key == "font-default") {
        if (value != "serif" && value != "sans-serif") {
            why_not = "A page that names no font is shown in a serif or a sans-serif face.";
            return false;
        }
        settings.font_default = std::string(value);
        return true;
    }
    if (key == "font-serif" || key == "font-sans-serif" || key == "font-monospace") {
        std::string family = trimmed(value);
        if (family.size() > 100 || has_control_or_space(family, false)
            || family.find_first_of("\"',;{}<>") != std::string::npos) {
            why_not = "That is not a font family's name.";
            return false;
        }
        (key == "font-serif" ? settings.font_serif : key == "font-sans-serif" ? settings.font_sans_serif : settings.font_monospace)
            = std::move(family);
        return true;
    }
    if (key == "page-colors") {
        if (value != "auto" && value != "light" && value != "dark") {
            why_not = "Pages are shown light, dark, or as the system is set.";
            return false;
        }
        settings.page_colors = value == "light" ? Settings::Colors::Light : value == "dark" ? Settings::Colors::Dark : Settings::Colors::Auto;
        return true;
    }
    if (key == "reduced-motion") {
        if (value != "auto" && value != "on" && value != "off") {
            why_not = "Motion is reduced, not reduced, or as the system is set.";
            return false;
        }
        settings.reduced_motion = value == "on" ? Settings::Motion::Reduced : value == "off" ? Settings::Motion::Full : Settings::Motion::Auto;
        return true;
    }
    if (key == "languages") {
        // Kept as the tags it holds, a comma and a space between; a list
        // with something in it that is no language tag is not taken.
        std::string const written_in = trimmed(value);
        std::vector<std::string> const tags = net::parse_language_list(written_in);
        std::size_t named = 0;
        bool in_word = false;
        for (char const c : written_in) {
            bool const between = c == ',' || c == ';' || c == ' ' || c == '\t';
            named += !between && !in_word ? 1 : 0;
            in_word = !between;
        }
        if (named != tags.size()) {
            why_not = "Languages are written as tags with commas between, the one you would soonest read first: de-DE, de, en. Up to ten.";
            return false;
        }
        std::string list;
        for (std::string const& tag : tags)
            list += (list.empty() ? "" : ", ") + tag;
        settings.languages = std::move(list);
        return true;
    }
    if (key == "theme") {
        std::string file = trimmed(value);
        if (file.size() > 4000 || has_control_or_space(file, false)) {
            why_not = "That is not a theme's file.";
            return false;
        }
        settings.theme = std::move(file);
        return true;
    }
    if (key == "new-tab-clock") {
        if (value != "digital" && value != "analog" && value != "none") {
            why_not = "The new-tab page's clock shows the time in figures, as a clock face, or not at all.";
            return false;
        }
        settings.new_tab_clock = value == "analog" ? Settings::NewTabClock::Analog
            : value == "none" ? Settings::NewTabClock::None : Settings::NewTabClock::Digital;
        return true;
    }
    if (key == "download-animation") {
        bool const own = value.starts_with(own_download_bar_prefix) && is_download_bar_id(value.substr(own_download_bar_prefix.size()));
        if (value != "theme" && value != "none" && !own && !builtin_download_bar(value)) {
            why_not = "There is no download animation by that name.";
            return false;
        }
        settings.download_animation = std::string(value);
        return true;
    }
    if (Words const* const known = words_of(key)) {
        if (value.empty() || std::ranges::find(known->words, value) == known->words.end()) {
            why_not = known->why_not;
            return false;
        }
        settings.*known->member = std::string(value);
        return true;
    }
    if (key == "new-tab-widgets") {
        std::string list;
        std::vector<std::string> const named = new_tab_widgets_of(value);
        for (std::string const& widget : named)
            list += (list.empty() ? "" : ",") + widget;
        if (list != value) {
            why_not = "The new-tab page has no widget by that name.";
            return false;
        }
        settings.new_tab_widgets = std::move(list);
        return true;
    }
    if (key == "new-tab-font" || key == "new-tab-clock-font") {
        // A family's name, which is written into the page's style: nothing
        // that could end the string it stands in.
        std::string family = trimmed(value);
        if (family.size() > 120 || has_control_or_space(family, false) || family.find_first_of("\"\\<>{};") != std::string::npos) {
            why_not = "That is not a font family's name.";
            return false;
        }
        (key == "new-tab-font" ? settings.new_tab_font : settings.new_tab_clock_font) = std::move(family);
        return true;
    }
    if (key == "new-tab-text-color" || key == "new-tab-accent") {
        std::optional<std::string> const color = value == "auto" ? std::optional<std::string>("auto") : color_text(value);
        if (!color) {
            why_not = "That is not a color. Write one as #rrggbb.";
            return false;
        }
        (key == "new-tab-text-color" ? settings.new_tab_text_color : settings.new_tab_accent) = *color;
        return true;
    }
    if (key == "new-tab-wallpaper-color") {
        std::size_t const comma = value.find(',');
        std::optional<std::string> const first = color_text(value.substr(0, comma));
        std::optional<std::string> const second = comma == std::string_view::npos ? first : color_text(value.substr(comma + 1));
        if (!first || !second) {
            why_not = "That is not a color, or two with a comma between. Write one as #rrggbb.";
            return false;
        }
        settings.new_tab_wallpaper_color = comma == std::string_view::npos ? *first : *first + "," + *second;
        return true;
    }
    if (key == "new-tab-dim" || key == "new-tab-blur") {
        int const most = key == "new-tab-dim" ? 90 : 40;
        std::optional<int> const number = whole_number(value);
        if (!number || *number > most) {
            why_not = key == "new-tab-dim" ? "A wallpaper is darkened by 0 to 90 percent." : "A wallpaper is blurred by 0 to 40 pixels.";
            return false;
        }
        (key == "new-tab-dim" ? settings.new_tab_dim : settings.new_tab_blur) = *number;
        return true;
    }
    if (key == "new-tab-name") {
        std::string name = trimmed(value);
        if (name.size() > 60 || has_control_or_space(name, false)) {
            why_not = "That name is too long for the greeting.";
            return false;
        }
        settings.new_tab_name = std::move(name);
        return true;
    }
    if (key == "new-tab-wallpaper") {
        if (value != "default" && value != "sashfold" && value != "picture" && value != "folder" && value != "color" && value != "none") {
            why_not = "The new-tab page's wallpaper is the default, one of Sashfold's, a picture of yours, a folder of yours, a color, or none.";
            return false;
        }
        settings.new_tab_wallpaper = value == "sashfold" ? Settings::NewTabWallpaper::Sashfold
            : value == "picture" ? Settings::NewTabWallpaper::Picture
            : value == "folder" ? Settings::NewTabWallpaper::Folder
            : value == "color" ? Settings::NewTabWallpaper::Color
            : value == "none" ? Settings::NewTabWallpaper::None : Settings::NewTabWallpaper::Default;
        return true;
    }
    if (key == "new-tab-wallpaper-sashfold") {
        // "shuffle", or one's name: a file's name without its ending.
        bool const named = !value.empty() && value.size() <= 64 && std::ranges::all_of(value, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
        });
        if (!named) {
            why_not = "That is not the name of one of Sashfold's wallpapers.";
            return false;
        }
        settings.new_tab_wallpaper_sashfold = std::string(value);
        return true;
    }
    if (key == "new-tab-wallpaper-picture" || key == "new-tab-wallpaper-folder") {
        std::string path = trimmed(value);
        if (path.size() > 4000 || has_control_or_space(path, false)) {
            why_not = key == "new-tab-wallpaper-picture" ? "That is not a picture's path." : "That is not a folder's path.";
            return false;
        }
        (key == "new-tab-wallpaper-picture" ? settings.new_tab_wallpaper_picture : settings.new_tab_wallpaper_folder) = std::move(path);
        return true;
    }
    if (key == "new-tab-world-clocks") {
        if (!valid_world_clocks(value, why_not))
            return false;
        // (Kept as the database spells each zone.)
        settings.new_tab_world_clocks = world_clocks_text(world_clocks_of(value));
        return true;
    }
    if (key == "proxy") {
        if (value != "none" && value != "system" && value != "manual" && value != "script") {
            why_not = "The proxy is none, the system's, the servers named here, or a proxy script.";
            return false;
        }
        settings.proxy = value == "none" ? Settings::Proxy::None : value == "manual" ? Settings::Proxy::Manual
            : value == "script" ? Settings::Proxy::Script : Settings::Proxy::System;
        return true;
    }
    if (key == "proxy-http" || key == "proxy-https" || key == "proxy-socks") {
        std::string address = trimmed(value);
        net::ProxyServer::Kind const unsaid = key == "proxy-socks" ? net::ProxyServer::Kind::Socks5 : net::ProxyServer::Kind::Http;
        std::optional<net::ProxyServer> const parsed = address.empty() ? std::nullopt : net::parse_proxy_address(address, unsaid);
        if (!address.empty() && (address.size() > 400 || has_control_or_space(address, true) || !parsed || parsed->direct())) {
            why_not = "That is not a proxy's address. Write it as host:port, with http://, https://, socks5:// or socks4:// in front when it matters.";
            return false;
        }
        (key == "proxy-http" ? settings.proxy_http : key == "proxy-https" ? settings.proxy_https : settings.proxy_socks) = std::move(address);
        return true;
    }
    if (key == "proxy-bypass") {
        std::string list = trimmed(value);
        if (list.size() > 2000 || has_control_or_space(list, false)) {
            why_not = "That list is too long, or has something in it that is no host.";
            return false;
        }
        settings.proxy_bypass = std::move(list);
        return true;
    }
    if (key == "proxy-script") {
        std::string address = trimmed(value);
        std::optional<net::Url> const url = address.empty() ? std::nullopt : net::parse_url(address);
        bool const known = url && (url->scheme == "http" || url->scheme == "https" || url->scheme == "data");
        if (!address.empty() && (address.size() > 8000 || has_control_or_space(address, true) || !known)) {
            why_not = "That is not the address of a proxy script. It begins with http:// or https://.";
            return false;
        }
        settings.proxy_script = std::move(address);
        return true;
    }
    why_not = "There is no setting by that name.";
    return false;
}

std::optional<std::string> setting_text(Settings const& settings, std::string_view key)
{
    if (bool Settings::* const member = switch_of(key))
        return std::string(settings.*member ? "on" : "off");
    if (key == "startup")
        return std::string(startup_name(settings.startup));
    if (key == "new-tab")
        return std::string(new_tab_name(settings.new_tab));
    if (key == "home-page")
        return settings.home_page;
    if (key == "downloads-folder")
        return settings.downloads_folder;
    if (key == "default-zoom")
        return std::to_string(settings.default_zoom);
    if (key == "downloads-at-once")
        return std::to_string(settings.downloads_at_once);
    if (key == "download-retries")
        return std::to_string(settings.download_retries);
    if (key == "history-days")
        return std::to_string(settings.history_days);
    if (key == "font-size")
        return std::to_string(settings.font_size);
    if (key == "font-size-minimum")
        return std::to_string(settings.font_size_minimum);
    if (key == "font-default")
        return settings.font_default;
    if (key == "font-serif")
        return settings.font_serif;
    if (key == "font-sans-serif")
        return settings.font_sans_serif;
    if (key == "font-monospace")
        return settings.font_monospace;
    if (key == "page-colors")
        return std::string(settings.page_colors == Settings::Colors::Light ? "light" : settings.page_colors == Settings::Colors::Dark ? "dark" : "auto");
    if (key == "reduced-motion")
        return std::string(settings.reduced_motion == Settings::Motion::Reduced ? "on" : settings.reduced_motion == Settings::Motion::Full ? "off" : "auto");
    if (key == "languages")
        return settings.languages;
    if (key == "theme")
        return settings.theme;
    if (key == "new-tab-clock")
        return std::string(settings.new_tab_clock == Settings::NewTabClock::Analog ? "analog"
                : settings.new_tab_clock == Settings::NewTabClock::None ? "none" : "digital");
    if (key == "new-tab-wallpaper") {
        switch (settings.new_tab_wallpaper) {
        case Settings::NewTabWallpaper::Sashfold: return std::string("sashfold");
        case Settings::NewTabWallpaper::Picture: return std::string("picture");
        case Settings::NewTabWallpaper::Folder: return std::string("folder");
        case Settings::NewTabWallpaper::Color: return std::string("color");
        case Settings::NewTabWallpaper::None: return std::string("none");
        case Settings::NewTabWallpaper::Default: break;
        }
        return std::string("default");
    }
    if (key == "new-tab-wallpaper-sashfold")
        return settings.new_tab_wallpaper_sashfold;
    if (key == "new-tab-wallpaper-picture")
        return settings.new_tab_wallpaper_picture;
    if (key == "new-tab-wallpaper-folder")
        return settings.new_tab_wallpaper_folder;
    if (key == "new-tab-world-clocks")
        return settings.new_tab_world_clocks;
    if (key == "download-animation")
        return settings.download_animation;
    if (Words const* const known = words_of(key))
        return settings.*known->member;
    if (key == "new-tab-widgets")
        return settings.new_tab_widgets;
    if (key == "new-tab-font")
        return settings.new_tab_font;
    if (key == "new-tab-clock-font")
        return settings.new_tab_clock_font;
    if (key == "new-tab-text-color")
        return settings.new_tab_text_color;
    if (key == "new-tab-accent")
        return settings.new_tab_accent;
    if (key == "new-tab-wallpaper-color")
        return settings.new_tab_wallpaper_color;
    if (key == "new-tab-dim")
        return std::to_string(settings.new_tab_dim);
    if (key == "new-tab-blur")
        return std::to_string(settings.new_tab_blur);
    if (key == "new-tab-name")
        return settings.new_tab_name;
    if (key == "proxy")
        return std::string(settings.proxy == Settings::Proxy::None ? "none" : settings.proxy == Settings::Proxy::Manual ? "manual"
                : settings.proxy == Settings::Proxy::Script ? "script" : "system");
    if (key == "proxy-http")
        return settings.proxy_http;
    if (key == "proxy-https")
        return settings.proxy_https;
    if (key == "proxy-socks")
        return settings.proxy_socks;
    if (key == "proxy-bypass")
        return settings.proxy_bypass;
    if (key == "proxy-script")
        return settings.proxy_script;
    return std::nullopt;
}

std::string settings_json(Settings const& settings, std::span<std::pair<std::string, std::string> const> others)
{
    std::string out = "{\n  \"version\": 1";
    for (std::string_view const key : keys) {
        out += ",\n  \"" + std::string(key) + "\": ";
        if (key == "search") {
            if (settings.search_url.empty())
                out += "null";
            else
                out += "{ \"name\": " + quoted(settings.search_name) + ", \"url\": " + quoted(settings.search_url) + " }";
        } else if (bool Settings::* const member = switch_of(key)) {
            out += settings.*member ? "true" : "false";
        } else if (is_number_key(key)) {
            out += *setting_text(settings, key);
        } else {
            out += quoted(*setting_text(settings, key));
        }
    }
    for (auto const& [name, value] : others)
        out += ",\n  " + quoted(name) + ": " + value;
    return out + "\n}\n";
}

std::optional<Settings> parse_settings(std::string_view json, std::vector<std::pair<std::string, std::string>>* others)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    if (!root || !root->is_object())
        return std::nullopt;
    Settings settings;
    std::string unused;
    for (auto const& [name, value] : root->as_object()) {
        if (name == "version")
            continue;
        if (name == "search") {
            // An engine is its address, with a name to call it by.
            JsonValue const* const its_url = value.get("url");
            JsonValue const* const its_name = value.get("name");
            if (its_url && its_url->is_string() && search_url_valid(its_url->as_string())) {
                settings.search_url = its_url->as_string();
                settings.search_name = its_name && its_name->is_string() && !its_name->as_string().empty() ? its_name->as_string()
                                                                                                           : settings.search_url;
            }
            continue;
        }
        if (std::find(keys.begin(), keys.end(), std::string_view(name)) == keys.end()) {
            if (others)
                others->emplace_back(name, written(value));
            continue;
        }
        // A value the setting cannot have leaves it as a new profile has it.
        if (switch_of(name)) {
            if (value.is_bool())
                set_setting(settings, name, value.as_bool() ? "on" : "off", unused);
        } else if (is_number_key(name)) {
            if (value.is_number() && value.as_number() >= 0 && value.as_number() <= 100000)
                set_setting(settings, name, std::to_string(static_cast<int>(std::lround(value.as_number()))), unused);
        } else if (value.is_string()) {
            set_setting(settings, name, value.as_string(), unused);
        }
    }
    return settings;
}

Settings SettingsStore::get() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_settings;
}

bool SettingsStore::set(Settings const& settings)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (m_settings == settings)
        return false;
    m_settings = settings;
    ++m_changes;
    return true;
}

bool SettingsStore::set_value(std::string_view key, std::string_view value, std::string& why_not)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    Settings changed = m_settings;
    if (!set_setting(changed, key, value, why_not))
        return false;
    if (!(changed == m_settings)) {
        m_settings = std::move(changed);
        ++m_changes;
    }
    return true;
}

std::string SettingsStore::json() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return settings_json(m_settings, m_others);
}

bool SettingsStore::restore(std::string_view json)
{
    std::vector<std::pair<std::string, std::string>> others;
    std::optional<Settings> const read = parse_settings(json, &others);
    if (!read)
        return false;
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (!(m_settings == *read) || m_others != others) {
        m_settings = *read;
        m_others = std::move(others);
        ++m_changes;
    }
    return true;
}

std::uint64_t SettingsStore::changes() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_changes;
}

}
