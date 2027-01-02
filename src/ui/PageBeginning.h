#pragma once

// What a page's engine is made from, as the window gives it: the tab as it
// stands, with the history it came with, and what the reader has set. It
// crosses as bytes (core/Wire.h), like all the window tells a page from then
// on (ui/PageNews.h). What only the browser's own pages go by — where its
// folders are, its themes, which sites may notify — is a message by itself:
// a page of the web has no use for it.

#include "ui/Browser.h"
#include "ui/PageAsks.h"
#include "ui/PageNews.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::ui::begin {

struct Page {
    Theme theme;
    Rect rect; // the page's part of the window
    float scale = 1;

    // The tab. An entry comes with its page, where the tab has it: a PDF as
    // its file, with what the reader has typed in it, and opened again.
    std::string container;
    std::vector<HistoryEntry> history;
    std::vector<asks::GoElsewhere::Kept> pages; // of entries that come without theirs
    std::size_t index = 0;
    int scroll_y = 0;
    std::vector<std::uint8_t> icon; // said_icon
    std::string favicon_key;
    std::uint64_t id = 0;
    bool side = false;
    bool panel = false;
    bool offscreen = false;
    std::uint64_t flow = 0;
    Rect panel_room;
    bool blank = false; // the one blank entry every new tab begins as
    bool shown = false;

    bool window_active = true;
    bool window_visible = true;
    bool video_layers = true;
    bool in_layers = false;
    std::uint64_t script_heap_limit = 0;
    std::string downloads_directory;
    bool notifications_available = false;
    news::Containers containers;
    news::CaretBlinks caret;
    news::SpellingIs spelling;
    news::PageSettings settings;
    bool devtools_open = false;
    int devtools_height = 0;
    bool find_open = false;
    std::string find_query;
    std::map<std::string, int> zoom_levels;
    int default_zoom = 100;
    std::vector<asks::GoElsewhere::Area> session; // the tab's sessionStorage
    std::uint64_t loads_heard = 0; // as the window has sent them: none is on its way
    std::uint64_t loads_begun = 0;

    // A page that is shown in a frame of another page (a frame of another
    // site than the page it is in): the origins of the documents it is
    // inside, the nearest first, as the window knows them; the site of the
    // tab, under which its own site keeps what it stores there; the frame's
    // name and the sandboxing flags its documents are made with; and whether
    // the window that holds the frame is the tab's own page's.
    struct Framed {
        std::vector<std::string> inside;
        std::string within;
        std::string name;
        std::uint32_t sandbox = 0;
        bool under_the_top = true;
        template<typename Wire> void fields(Wire& wire) { wire(inside, within, name, sandbox, under_the_top); }
        bool operator==(Framed const&) const = default;
    };
    std::optional<Framed> framed;
};

struct OwnPages {
    std::string profile_folder;
    std::string user_themes_directory;
    std::string wallpapers_directory;
    std::string weather_directory;
    std::string theme_gallery;
    std::string bookmark_backups_directory;
    std::string bookmark_sources_home;
    std::string shipped_theme_file;
    std::string theme_file_now;
    news::ThemePresets theme_presets;
    news::UpdateNotice update;
    bool updates_available = true;
    std::map<std::string, bool> notification_sites;
    news::FilterLists filters;
    news::SystemLanguages languages;
    news::ProxyWords proxies;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(profile_folder, user_themes_directory, wallpapers_directory, weather_directory, theme_gallery, bookmark_backups_directory,
            bookmark_sources_home, shipped_theme_file, theme_file_now, theme_presets, update, updates_available, notification_sites, filters,
            languages, proxies);
    }
    bool operator==(OwnPages const&) const = default;
};

std::vector<std::uint8_t> encode(Page const& page);
// One entry with its page, as a page that is left gives it to the window to
// keep. The window does not open it: a PDF's would be read there.
std::vector<std::uint8_t> encode_entry(HistoryEntry const& entry);
std::vector<std::uint8_t> encode(OwnPages const& own);
// Nothing, unless the bytes are one whole message and no more, and make sense.
std::optional<Page> decode_page(std::uint8_t const* bytes, std::size_t size);
std::optional<OwnPages> decode_own_pages(std::uint8_t const* bytes, std::size_t size);

}
