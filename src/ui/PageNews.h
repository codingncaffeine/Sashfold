#pragma once

// What the window tells its pages: a setting they keep a copy of, or that
// something has happened; and to one page, what the reader does to it
// (ui/PageInput.h). Each is a message of plain values that can
// cross to another process as bytes (core/Wire.h), and none carries anything
// of the window's own: no pointer, no function.
//
// The order of PageNews is the wire's: a new message goes at its end.

#include "core/Wire.h"
#include "ui/PageInput.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace sashfold::ui::news {

struct FilterList {
    std::string name;
    std::uint64_t rules = 0;
    template<typename Wire> void fields(Wire& wire) { wire(name, rules); }
    bool operator==(FilterList const&) const = default;
};

// Where something of the browser's own is: a folder, or the address of a list.
struct Place {
    enum class What : std::uint8_t { Profile, Downloads, Wallpapers, Weather, UserThemes, ThemeGallery, BookmarkBackups, BookmarkSources };
    What what = What::Profile;
    std::string where;
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(what, What::BookmarkSources);
        wire(where);
    }
    bool operator==(Place const&) const = default;
};
struct ThemePresets {
    struct One {
        std::string name;
        std::string path;
        template<typename Wire> void fields(Wire& wire) { wire(name, path); }
        bool operator==(One const&) const = default;
    };
    std::vector<One> presets;
    template<typename Wire> void fields(Wire& wire) { wire(presets); }
    bool operator==(ThemePresets const&) const = default;
};
struct Containers {
    struct One {
        std::string name;
        std::uint8_t red = 0;
        std::uint8_t green = 0;
        std::uint8_t blue = 0;
        std::uint8_t alpha = 255;
        std::uint32_t id = 0;
        std::string title;
        std::string icon;
        template<typename Wire> void fields(Wire& wire) { wire(name, red, green, blue, alpha, id, title, icon); }
        bool operator==(One const&) const = default;
    };
    std::vector<One> containers;
    template<typename Wire> void fields(Wire& wire) { wire(containers); }
    bool operator==(Containers const&) const = default;
};
struct FilterLists {
    std::vector<FilterList> lists;
    std::string folder;
    template<typename Wire> void fields(Wire& wire) { wire(lists, folder); }
    bool operator==(FilterLists const&) const = default;
};
struct UpdatesAvailable {
    bool available = false;
    template<typename Wire> void fields(Wire& wire) { wire(available); }
    bool operator==(UpdatesAvailable const&) const = default;
};
struct UpdateNotice {
    std::string newer_version;
    bool checks = false;
    bool waits = false;
    bool installs = false;
    template<typename Wire> void fields(Wire& wire) { wire(newer_version, checks, waits, installs); }
    bool operator==(UpdateNotice const&) const = default;
};
struct SystemLanguages {
    std::vector<std::string> languages;
    template<typename Wire> void fields(Wire& wire) { wire(languages); }
    bool operator==(SystemLanguages const&) const = default;
};
// What the settings page says of the proxies, in words: who signs in to them,
// and with what, is the window's alone.
struct ProxyWords {
    bool overridden = false;
    std::string system;
    template<typename Wire> void fields(Wire& wire) { wire(overridden, system); }
    bool operator==(ProxyWords const&) const = default;
};
struct ScriptHeapLimit {
    std::uint64_t bytes = 0;
    template<typename Wire> void fields(Wire& wire) { wire(bytes); }
    bool operator==(ScriptHeapLimit const&) const = default;
};
struct CaretBlinks {
    bool blinks = true;
    struct Fixed {
        std::int32_t half_ms = 0;
        std::int32_t timeout_ms = 0;
        template<typename Wire> void fields(Wire& wire) { wire(half_ms, timeout_ms); }
        bool operator==(Fixed const&) const = default;
    };
    std::optional<Fixed> fixed;
    template<typename Wire> void fields(Wire& wire) { wire(blinks, fixed); }
    bool operator==(CaretBlinks const&) const = default;
};
struct WindowActive {
    bool active = false;
    template<typename Wire> void fields(Wire& wire) { wire(active); }
    bool operator==(WindowActive const&) const = default;
};
struct WindowVisible {
    bool visible = false;
    template<typename Wire> void fields(Wire& wire) { wire(visible); }
    bool operator==(WindowVisible const&) const = default;
};
struct Notifications {
    std::map<std::string, bool> sites;
    bool available = false;
    template<typename Wire> void fields(Wire& wire) { wire(sites, available); }
    bool operator==(Notifications const&) const = default;
};
struct Devtools {
    bool open = false;
    template<typename Wire> void fields(Wire& wire) { wire(open); }
    bool operator==(Devtools const&) const = default;
};
struct DevtoolsHeight {
    std::int32_t height = 0;
    template<typename Wire> void fields(Wire& wire) { wire(height); }
    bool operator==(DevtoolsHeight const&) const = default;
};

// Those that say only that it happened.
struct Happened {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Happened const&) const = default;
};
struct CloseMenus : Happened { };
struct ClockMoved : Happened { };
struct PermissionsChanged : Happened { };
struct CaptureDevicesChanged : Happened { };
struct ClearSessionStorage : Happened { };

// What came of a page's ask for files (asks::ChooseFiles): none of them where
// the reader chose none, or nothing where nobody was asked; and the names of
// those that cannot be read.
struct FilesChosen {
    std::uint64_t number = 0;
    std::optional<std::vector<chosen::File>> files;
    std::vector<std::string> unreadable {};
    template<typename Wire> void fields(Wire& wire) { wire(number, files, unreadable); }
    bool operator==(FilesChosen const&) const = default;
};
// What came of asks::AskCapture: allowed, blocked, or not answered.
struct CaptureAnswer {
    std::uint64_t number = 0;
    std::optional<bool> allowed;
    template<typename Wire> void fields(Wire& wire) { wire(number, allowed); }
    bool operator==(CaptureAnswer const&) const = default;
};

// A localStorage area the page has opened was changed by another page, or was
// emptied by the reader, which no document hears of (`heard`). The key, what it
// had and what it has now; no key where all of it was cleared. `number` is the
// change's among the area's (ui/ProfileDoor.h).
struct AreaChanged {
    std::string origin;
    std::optional<std::string> key;
    std::optional<std::string> old;
    std::optional<std::string> value;
    std::string url;
    std::uint64_t number = 0;
    bool heard = true;
    template<typename Wire> void fields(Wire& wire) { wire(origin, key, old, value, url, number, heard); }
    bool operator==(AreaChanged const&) const = default;
};

// What a web page's own side goes by of what the reader has set. The browser's
// own pages read the settings themselves.
struct PageSettings {
    bool open_pdfs = true;
    bool downloads_status_bar = true;
    bool open_tabs_in_front = false;
    bool https_only = false;
    bool keep_certificate_exceptions = false;
    template<typename Wire> void fields(Wire& wire) { wire(open_pdfs, downloads_status_bar, open_tabs_in_front, https_only, keep_certificate_exceptions); }
    bool operator==(PageSettings const&) const = default;
};

// Whether there is a dictionary and words are checked. `version` is another
// whenever the dictionary is: every text is to be checked again.
struct SpellingIs {
    bool there = false;
    bool ready = false;
    bool enabled = false;
    std::uint64_t version = 0;
    template<typename Wire> void fields(Wire& wire) { wire(there, ready, enabled, version); }
    bool operator==(SpellingIs const&) const = default;
};

// The load the page was left for brought no page (a file that was saved, a
// stop): the tab shows this one again. `sent` is the loads the window has sent
// the tab; `theme` the theme that was put on by it, if one was.
struct CameBack {
    std::uint64_t sent = 0;
    std::uint64_t begun = 0;
    std::string status;
    std::string theme;
    template<typename Wire> void fields(Wire& wire) { wire(sent, begun, status, theme); }
    bool operator==(CameBack const&) const = default;
};

using PageNews = std::variant<Place, ThemePresets, Containers, FilterLists, UpdatesAvailable, UpdateNotice, SystemLanguages, ProxyWords, ScriptHeapLimit, CaretBlinks,
    WindowActive, WindowVisible, Notifications, Devtools, DevtoolsHeight, CloseMenus, ClockMoved, PermissionsChanged, CaptureDevicesChanged,
    ClearSessionStorage, FilesChosen, CaptureAnswer,
    Act, PointerMoved, PointerPressed, PointerReleased, Wheel, ScrollPixels, ZoomAt, KeyPressed, Paste, Typed, Composed, FocusEntered, OpenMenu, Find, FindStep,
    DragEntered, DragMoved, DragDropped, DragOutEnded, Load, Open, GoBy, Reload, BecomeNewTab, ShowInternal, Shown, Status, MayClose, NotificationAnswered,
    NoticeEvent, SignInFlow, ExtensionOverPage, ThemeIs, FramesAsked, Inject, AreaChanged, PageSettings, SpellingIs, CameBack, DoneToWindow, LinkIs, DoneToFrame, FrameIs>;

// Whether only the browser's own pages have a use for it: where the reader's
// folders are, their themes, their proxy. A page of the web is not told.
bool is_for_own_pages(PageNews const& news);

std::vector<std::uint8_t> encode(PageNews const& news);
// Nothing for bytes that are no message, cut short, or run on past its end.
std::optional<PageNews> decode(std::uint8_t const* bytes, std::size_t size);

}
