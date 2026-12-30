#pragma once

// Pages the shell generates itself: error pages — including the
// certificate-error page, which offers no way through on purpose — the
// about:sashfold page, and the view-source and plain-text wrappers. All are
// ordinary HTML rendered by the engine, so they look the same on every OS
// and need nothing the engine cannot already do.

#include "core/Bitmap.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::ui {

inline constexpr std::string_view version_string = "0.3 (preview)";

std::string html_escape(std::string_view text);

// An internal page of the shell's: `body` under the style they all share,
// and `more_style` (a <style> element) after it for a page with a look of
// its own.
std::string internal_page(std::string_view title, std::string_view body, std::string_view more_style = {});

// The look the pages that manage something share — the bookmarks, the
// history, the downloads, the settings: a title with a search beside it,
// places down the left, and on the right a card that lists what is kept,
// each row with what can be done to it. A <style> element for internal_page.
std::string_view manager_page_style();

// What an internal page's own address asks, read from its query: each
// name with its value, in order, as a form sends them (+ a space, %xx a
// byte). And a value written into such a query.
std::vector<std::pair<std::string, std::string>> query_fields(std::string_view query);
std::string encode_query_value(std::string_view value);

// What the new-tab page is drawn from: the local time it opens at and the
// milliseconds until the next minute (its clock ticks from there on the
// page's own timers), the date in words (empty: none is written), the
// pictures it rotates through as file: URLs with the one to show first at
// the front, how long each stays (0 never rotates), and the theme's colors
// — the page belongs to the chrome. And what the reader chose with the
// page's own cog: the clock as figures, as a face with hands, or none; the
// figures counting twelve hours; the greeting.
struct NewTabPage {
    enum class Clock : std::uint8_t { Digital, Analog, None };

    int hour = 0;
    int minute = 0;
    int next_minute_ms = 60000;
    std::string date;
    Clock clock = Clock::Digital;
    bool twelve_hour = false;
    bool greeting = true;
    // The cog's panel: whether it is open, what it says of the last choice
    // when that could not be taken, and how the date's parts are set (the
    // panel has a switch for each).
    bool customizing = false;
    // How far down its rows the panel was scrolled when the choice that
    // made this page was taken: it opens there again, not at its top.
    int panel_scroll = 0;
    std::string notice;
    bool day = true;
    bool month_and_day = true;
    bool year = false;
    std::vector<std::string> pictures;
    int rotate_ms = 20000;
    // The pictures are a wallpaper — Sashfold's own or the reader's — and
    // not the theme's: the words over it carry a shadow, to read over
    // whatever it shows.
    bool over_wallpaper = false;
    // The wallpaper is a video: it plays without sound, over and over, for
    // as long as the page can be seen.
    bool video = false;
    // The wallpaper as the cog's panel shows it: which kind is chosen;
    // Sashfold's own, each by name with its address, for the panel's small
    // pictures, and which of them is chosen ("shuffle", or a name); the
    // reader's picture and folder; and why no wallpaper could be shown
    // where one was asked for.
    enum class Wallpaper : std::uint8_t { Default, Sashfold, Picture, Folder, None };
    Wallpaper wallpaper = Wallpaper::Default;
    struct Own {
        std::string name;
        std::string url;
    };
    std::vector<Own> sashfold_wallpapers;
    std::string sashfold_choice = "shuffle";
    std::string wallpaper_picture;
    std::string wallpaper_folder;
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
    Color background;
    Color background_end;
    Color text;
    Color text_muted;
};

// A clock, a greeting by the hour and the date over a wallpaper or the
// theme's pictures, or over a gradient of the theme's colors when there is
// neither; and a cog in the corner that opens a panel to choose how the
// page looks. A choice is
// an address of the page's own (about:newtab?customize=1&set=<key>&to=
// <value>), which the shell honors from this page alone. Zero network.
std::string new_tab_page(NewTabPage const& page);

// A load that failed before any document arrived.
std::string error_page(std::string_view heading, std::string_view detail, std::string_view url);

// Certificate validation failed: what failed, in words, from the
// validator's reason; and under Advanced, the way on to the site anyway when
// `proceed` (an address the shell honors from this page alone) is given,
// or why there is none (`no_proceed`: the site's HSTS, a revoked
// certificate), as Chrome and Firefox offer and refuse it.
std::string certificate_error_page(std::string_view host, std::string_view url, std::string_view reason = {},
    std::string_view proceed = {}, std::string_view no_proceed = {});

// A site that could not be reached over HTTPS while the reader's settings
// ask for HTTPS everywhere: what was tried and why it failed, and the way
// on over plain HTTP when `proceed` (an address the shell honors from this
// page alone) is given, or why there is none (`no_proceed`).
std::string https_only_page(std::string_view host, std::string_view http_url, std::string_view reason, std::string_view proceed,
    std::string_view no_proceed = {});

// What a private tab opens on (about:private): what is kept of it and what
// is not, in a few plain lines. `in_private` is whether the tab showing it
// is one; opened in any other tab the page says how to open one.
std::string private_tab_page(bool in_private);

// A navigation one of the session's blocklists refused: which list, which
// rule, and where the lists live. A site named as nefarious gets no way
// through; a filter list's `$document` rule is reported the same way.
std::string blocked_page(std::string_view url, std::string_view list, std::string_view rule, bool nefarious);
// The page for a navigation one of the reader's extensions refused, which
// names the extension and where it is turned off.
std::string extension_blocked_page(std::string_view url, std::string_view extension);

// `newer_version` is the release the update check was told of when it is
// later than this build, else empty; `update_checks` whether the check is
// on (ui/UpdateCheck.h); `update_waits` whether that release has been
// fetched and checked and takes this build's place at the next start
// (ui/UpdatePackage.h); `update_installs` whether this build is one that
// replaces itself with a newer release at all.
std::string about_sashfold_page(std::string_view newer_version = {}, bool update_checks = false, bool update_waits = false,
    bool update_installs = false);

// The raw bytes of a document as escaped, preformatted text.
std::string source_page(std::string_view url, std::vector<std::uint8_t> const& bytes);

// Plain text, shown preformatted.
std::string text_page(std::string_view title, std::vector<std::uint8_t> const& bytes);

// A picture opened on its own (HTML §7.4.5, an image document): the
// picture at `url`, at most the window's size, centered on a dark ground,
// with a light ground behind its transparent parts, as Chrome shows one.
std::string image_document_page(std::string_view url, std::string_view title);

// A video or a sound opened on its own (HTML §7.4.6, a media document): a
// video element with controls that plays it at once.
std::string media_document_page(std::string_view url, std::string_view title);

// A content type the engine cannot show and no downloads folder to save it
// to; nothing is written to disk.
std::string unsupported_content_page(std::string_view url, std::string_view content_type,
    std::size_t byte_count);

// What a download saved, and where; the file is never opened.
std::string download_page(std::string_view file_name, std::string_view path,
    std::size_t byte_count, std::string_view content_type, bool marked);

}
