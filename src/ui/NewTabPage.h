#pragma once

// The new-tab page: a clock, a greeting and the date over a wallpaper, and
// the panel its cog opens, where the reader chooses how all of it looks. The
// page is made here as HTML, in parts; a choice made on it changes the parts
// it touches and leaves the rest standing, so that a video behind the page
// plays on while its reader tries another font.

#include "core/Bitmap.h"
#include "ui/NewTabStore.h"
#include "ui/Weather.h"
#include "ui/Settings.h"

#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

// The sets Sashfold's own wallpapers come in, in the order they are offered.
// A wallpaper belongs to the set its file is named for: bluebird-03 is one of
// "bluebird".
struct WallpaperSet {
    std::string_view key;
    std::string_view label; // the set's, over its pictures
    std::string_view one; // what one of them is called, before its number
};
std::vector<WallpaperSet> const& wallpaper_sets();
// The key of the set a wallpaper's name puts it in; empty for one in none.
std::string_view wallpaper_set_of(std::string_view name);
// Whether the setting takes one at random, and whether it may take this one.
bool shuffles_wallpapers(std::string_view setting);
bool shuffle_takes(std::string_view setting, std::string_view name);

struct NewTabPage {
    // How the reader set it (the settings whose keys begin "new-tab-").
    Settings set;
    // The local time the page is made at. Its clock goes on from there by
    // itself.
    int year = 1970;
    int month = 1; // 1 to 12
    int day = 1;
    int weekday = 4; // 0 is Sunday
    int hour = 0;
    int minute = 0;
    int second = 0;

    // The cog's panel: whether it is open, which of its sections shows
    // (one of new_tab_sections()), how far down that was scrolled when the
    // choice that made this page was taken, and why the last choice could
    // not be, when it could not.
    bool customizing = false;
    std::string section;
    int panel_scroll = 0;
    std::string notice;

    // The pictures behind the page as file: URLs, the one to show first at
    // the front, and how long each stays (0 never rotates).
    std::vector<std::string> pictures;
    int rotate_ms = 20000;
    // They are a wallpaper — Sashfold's own or the reader's — and not the
    // theme's: the words over it may carry a shadow, to read over whatever
    // it shows.
    bool over_wallpaper = false;
    // The wallpaper is a video: it plays without sound, over and over, for
    // as long as the page can be seen.
    bool video = false;
    // Sashfold's own wallpapers, each by name with its address, for the
    // panel's small pictures; and why no wallpaper could be shown where one
    // was asked for.
    struct Own {
        std::string name;
        std::string url;
    };
    std::vector<Own> sashfold_wallpapers;
    std::string wallpaper_note;

    // Clocks for other places, in the reader's order: what each is called,
    // the zone it keeps (said in the panel), the time there as the page
    // opens, and how many days its date is from the reader's own.
    struct ZoneClock {
        std::string label;
        std::string zone;
        int hour = 0;
        int minute = 0;
        int day_offset = 0;
    };
    std::vector<ZoneClock> zone_clocks;
    // Whether another may be added (there are as many as the page shows).
    bool zone_clocks_full = false;

    // What the reader keeps in the page's widgets, and the moment it is read
    // at (seconds since the epoch), which the timer is told by; and how many
    // months from this one the calendar is turned to.
    NewTabContent content;
    std::int64_t moment = 0;
    int month_shown = 0;

    // The sites to go to, each with its icon (a data: URL, empty for none),
    // and what the field searches with (empty: no engine is chosen).
    // The weather, in the reader's unit, and the address of the folder its
    // pictures are in, with its slash (empty: there are none).
    WeatherReport weather;
    bool fahrenheit = false;
    std::string weather_pictures;
    struct Site {
        std::string title;
        std::string url;
        std::string host;
        std::string icon;
    };
    std::vector<Site> sites;
    std::string search_name;

    // The font families installed, for the panel to offer.
    std::vector<std::string> font_families;

    // The page's own colors, and the panel's, which are the browser's.
    Color background;
    Color background_end;
    Color text;
    Color text_muted;
    Color accent;
    Color panel_background;
    Color panel_text;
    Color panel_text_muted;
    Color panel_border;
    Color panel_field;
};

// The panel's sections by the names its addresses give them, the first
// being the one it opens on.
std::vector<std::string_view> new_tab_sections();

// The whole page. A choice on it is an address of the page's own
// (about:newtab?customize=1&set=<key>&to=<value>), which the shell honors
// from this page alone. Zero network.
std::string new_tab_page(NewTabPage const& page);

// The page's parts as they are now, as JSON: what the page's own script is
// given when it asks for a change (HostHooks::own_page_request). Each part
// comes with a mark of what is in it, so that one that has not changed is
// let be.
std::string new_tab_parts(NewTabPage const& page);

// The date with the parts the settings ask for, written their way:
// "Monday, January 5, 2026", "5 January", "2026-01-05". Empty for no part.
std::string new_tab_date(Settings const& set, int year, int month, int day, int weekday);

}
