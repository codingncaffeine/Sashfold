#pragma once

// about:settings: every setting the profile's files hold, a section at a
// time — what a start opens, downloads, zoom and spelling; themes and the
// bookmarks bar; the search engine and what the address bar offers; privacy
// and security; what the reader has said of single sites; containers; and
// the profile's own folder. A search looks through all of them at once. It
// is laid out as the bookmarks and history pages are, and acts the same
// way: a link or a form of the page names what is asked in the page's own
// address, the shell does it and draws the page again. Pure: the shell hands
// in the settings and what else the page lists.

#include "ui/Search.h"
#include "ui/Settings.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::ui {

// What an address of the page asks for, read from its query: what is looked
// at, and what is to be done.
struct SettingsRequest {
    std::string section; // "general", "appearance", "search", "privacy", "sites", "containers" or "profile"
    std::string search; // the words settings are looked for by

    std::optional<std::string> set; // a setting by its key in settings.json,
    std::string to; // and the value it is to have (ui/Settings.h)
    std::optional<std::string> engine; // a search engine on offer by its id, or "none"
    std::optional<std::string> engine_url; // one written in: its address,
    std::string engine_name; // and its name
    std::optional<std::string> theme; // a theme put on, by its name
    std::optional<std::string> theme_remove; // one of the reader's own taken away
    std::optional<std::string> bar; // the bookmarks bar: "always", "newtab" or "never"
    std::optional<std::string> spelling; // "on" or "off"
    std::optional<std::string> spelling_language;
    std::optional<std::string> notify; // a site's notifications:
    std::string notify_to; // "allow", "block" or "ask"
    std::optional<std::string> zoom_forget; // a site's own zoom, given up
    std::optional<std::string> container_add; // a new container's name
    std::optional<std::string> container; // one that is there, by name: given another color
    std::optional<std::string> container_title; // or another title,
    std::optional<std::string> container_remove; // or taken away
    std::optional<std::string> container_rename; // one whose title is being written (the view, nothing done yet)
    std::string color; // the color of a container added or changed, as #rrggbb
    bool choose_downloads = false; // the desktop's chooser, for the downloads folder
    // The pages open now become the home pages: "open" asks the shell which
    // they are, which answers in an address of the page's — "take", with
    // them in `to`, or "none" when no page of the web is open.
    std::string home;
    std::optional<std::string> open; // a folder shown by the desktop: "profile", "downloads" or "themes"
    bool keys = false; // the security keys' own window
    bool sure = false; // what was asked twice: a theme or a container taken away
    std::optional<std::string> reset; // a setting put back as a new profile has it, by its key

    // Whether it changes anything: such an address is not one to come back
    // to, and the entry keeps the view's.
    bool acts() const
    {
        return set || engine || engine_url || theme || (theme_remove && sure) || bar || spelling || spelling_language || notify
            || zoom_forget || reset || container_add || container || (container_remove && sure) || choose_downloads || open || keys
            || !home.empty();
    }
};

SettingsRequest settings_request_of(std::optional<std::string> const& url_query);
// The address of the view a request shows, without what it asked to be done.
std::string settings_view_address(SettingsRequest const& view);

struct SettingsPageContent {
    SettingsRequest view;
    Settings settings;
    std::string notice; // what was just done, in words; empty for nothing
    bool problem = false; // the notice says what could not be done

    // General.
    std::string downloads_folder; // where downloads go now; empty when nowhere
    bool can_choose_folder = false; // the desktop has a chooser to ask
    bool can_open_folders = false; // and can show a folder
    std::string system_languages; // the system's own languages, as a list: what is asked for when none is named
    std::string system_proxy; // what the system's own proxy settings come to, in a few words; empty: it names none
    bool proxy_overridden = false; // the browser was started with a proxy of its own (--proxy): the settings are not in use
    std::string proxy_extension; // the name of the extension whose proxy settings are in force; empty: none's
    bool spelling_available = false;
    bool spelling_on = true;
    std::string spelling_language;
    std::vector<std::string> spelling_languages;
    std::string version;
    std::string newer_version; // a later release the update check was told of
    bool updates_available = true; // false: this run was started with the check turned off
    bool update_installs = false; // this build replaces itself with a newer release

    // Appearance.
    bool system_dark = false; // what the desktop asks of programs now,
    bool system_reduced_motion = false; // for the settings that go by it
    struct ThemeRow {
        std::string name;
        std::string from; // "Comes with Sashfold", "Your own", "From another browser"
        bool on = false;
        bool removable = false;
    };
    std::vector<ThemeRow> themes;
    std::string bookmarks_bar = "always"; // "always", "newtab" or "never"

    // Search.
    std::span<SearchEngine const> engines = search_engines();

    // Privacy and security.
    std::size_t visits_kept = 0;
    std::vector<std::pair<std::string, std::size_t>> filter_lists; // each list found with how many rules it holds
    std::string filter_folder; // where the lists are read from
    bool security_keys_free = true; // no page's request has the keys now
    std::size_t certificate_exceptions = 0; // the certificates gone on to from a warning that are in force

    // Sites.
    std::vector<std::pair<std::string, bool>> notification_sites; // each with whether it is allowed
    std::vector<std::pair<std::string, int>> zoom_sites; // each with its percent
    // What else the reader has said of single sites, each by its origin
    // with the words for it ("Pop-ups allowed"): changed on the site's own
    // page (about:site).
    std::vector<std::pair<std::string, std::string>> site_answers;

    // Containers.
    struct ContainerRow {
        std::string name; // what its data is filed under: what an address of the page names it by
        std::string color; // #rrggbb
        std::string title = {}; // what it is called; empty: the name
        std::string const& shown() const { return title.empty() ? name : title; }
    };
    std::vector<ContainerRow> containers;

    // The profile.
    std::string profile_folder; // empty: this run keeps nothing
};

std::string settings_page(SettingsPageContent const& content);
// The page's own rules (a <style> element), over the managers' common ones:
// what the pages laid out like it share.
std::string_view settings_page_style();

// The colors a container is offered, as #rrggbb.
std::span<std::string_view const> container_colors();
// Whether a text is a color as the page writes one: # and six hex digits.
bool is_hex_color(std::string_view text);

}
