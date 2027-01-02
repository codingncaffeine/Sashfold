#pragma once

// What a page asks of the window it is shown in: only the window opens tabs,
// puts a theme on or writes the clipboard. Each is a message of plain values
// that can cross from another process as bytes (core/Wire.h), and what comes
// of it is the window's to decide: it holds nothing a page could reach the
// window's own things through. Which tab asks is not in the message, since
// the window knows whom it hears.
//
// The order of PageAsk is the wire's: a new message goes at its end.

#include "bindings/Away.h"
#include "ui/PageNews.h"

namespace sashfold::ui::asks {

// What needs no more words.
struct Plain {
    enum class What : std::uint8_t {
        CloseTab,
        SelectTab,
        PasteIntoPage,
        NewPrivateTab,
        ClearSessionStorage,
        TakeSettings,
        CaptureRulesChanged,
        DownloadsSeen,
        SecurityKeySettings,
        OpenPagesAsHomes, // the settings page is told which there are
        Wake, // the host looks at what it has to do
    };
    What what = What::Wake;
    template<typename Wire> void fields(Wire& wire) { wire.word(what, What::Wake); }
    bool operator==(Plain const&) const = default;
};
struct AskWhereToSave {
    std::uint64_t download = 0;
    template<typename Wire> void fields(Wire& wire) { wire(download); }
    bool operator==(AskWhereToSave const&) const = default;
};
// The focus leaves the page for the toolbar: its first stop, or its last.
struct FocusToolbar {
    bool backward = false;
    template<typename Wire> void fields(Wire& wire) { wire(backward); }
    bool operator==(FocusToolbar const&) const = default;
};
struct OpenDevtools {
    bool open = false;
    template<typename Wire> void fields(Wire& wire) { wire(open); }
    bool operator==(OpenDevtools const&) const = default;
};
struct DevtoolsView {
    std::uint8_t pane = 0;
    std::uint8_t side = 0;
    std::int32_t height = 0;
    template<typename Wire> void fields(Wire& wire) { wire(pane, side, height); }
    bool operator==(DevtoolsView const&) const = default;
};
// What the page would do with what is dragged over it.
struct DragAnswer {
    std::string operation;
    template<typename Wire> void fields(Wire& wire) { wire(operation); }
    bool operator==(DragAnswer const&) const = default;
};
// What a drag that began in the page carries; nothing once it is over.
struct DragData {
    struct Item {
        std::string type;
        std::string data;
        template<typename Wire> void fields(Wire& wire) { wire(type, data); }
        bool operator==(Item const&) const = default;
    };
    std::vector<Item> items;
    template<typename Wire> void fields(Wire& wire) { wire(items); }
    bool operator==(DragData const&) const = default;
};
// A paste key, sent back with what the clipboard holds.
struct PasteKey {
    std::uint32_t letter = 0;
    std::uint32_t produced = 0;
    bool ctrl = false;
    bool shift = false;
    bool alt = false;
    template<typename Wire> void fields(Wire& wire) { wire(letter, produced, ctrl, shift, alt); }
    bool operator==(PasteKey const&) const = default;
};
struct OpenTab {
    std::string address;
    std::string container;
    bool in_private = false;
    template<typename Wire> void fields(Wire& wire) { wire(address, container, in_private); }
    bool operator==(OpenTab const&) const = default;
};
struct PutOnTheme {
    std::string path;
    template<typename Wire> void fields(Wire& wire) { wire(path); }
    bool operator==(PutOnTheme const&) const = default;
};
struct SetThemePresets {
    news::ThemePresets now;
    template<typename Wire> void fields(Wire& wire) { wire(now); }
    bool operator==(SetThemePresets const&) const = default;
};
struct SetContainers {
    news::Containers now;
    std::string removed;
    template<typename Wire> void fields(Wire& wire) { wire(now, removed); }
    bool operator==(SetContainers const&) const = default;
};
struct MayNotify {
    std::string site;
    template<typename Wire> void fields(Wire& wire) { wire(site); }
    bool operator==(MayNotify const&) const = default;
};
struct SetNotificationSite {
    std::string site;
    std::optional<bool> allowed; // none: it may ask again
    template<typename Wire> void fields(Wire& wire) { wire(site, allowed); }
    bool operator==(SetNotificationSite const&) const = default;
};
struct ShowNotice {
    std::uint64_t id = 0;
    std::string site;
    std::string title;
    std::string body;
    std::string tag;
    std::string icon;
    bool require_interaction = false;
    bool silent = false;
    template<typename Wire> void fields(Wire& wire) { wire(id, site, title, body, tag, icon, require_interaction, silent); }
    bool operator==(ShowNotice const&) const = default;
};
struct CloseNotice {
    std::uint64_t id = 0;
    template<typename Wire> void fields(Wire& wire) { wire(id); }
    bool operator==(CloseNotice const&) const = default;
};
struct BringForward {
    std::string token; // the desktop's, which lets the window come to the front
    template<typename Wire> void fields(Wire& wire) { wire(token); }
    bool operator==(BringForward const&) const = default;
};
struct ForgetZoom {
    std::string site;
    template<typename Wire> void fields(Wire& wire) { wire(site); }
    bool operator==(ForgetZoom const&) const = default;
};
struct MayAskAgain {
    std::string origin;
    std::string permission;
    template<typename Wire> void fields(Wire& wire) { wire(origin, permission); }
    bool operator==(MayAskAgain const&) const = default;
};
struct StepZoom {
    std::int32_t direction = 0;
    template<typename Wire> void fields(Wire& wire) { wire(direction); }
    bool operator==(StepZoom const&) const = default;
};
// Whether the page lets its tab be closed (beforeunload).
struct LeaveAnswer {
    bool agreed = false;
    bool with_window = false;
    template<typename Wire> void fields(Wire& wire) { wire(agreed, with_window); }
    bool operator==(LeaveAnswer const&) const = default;
};
struct PreviewDownloadBar {
    struct Held {
        float fraction = 0;
        std::uint8_t mood = 0;
        float haste = 0;
        template<typename Wire> void fields(Wire& wire) { wire(fraction, mood, haste); }
        bool operator==(Held const&) const = default;
    };
    std::optional<Held> held;
    bool chosen = false;
    template<typename Wire> void fields(Wire& wire) { wire(held, chosen); }
    bool operator==(PreviewDownloadBar const&) const = default;
};
struct WriteClipboard {
    std::string text;
    std::string html;
    std::vector<std::uint8_t> png;
    template<typename Wire> void fields(Wire& wire) { wire(text, html, png); }
    bool operator==(WriteClipboard const&) const = default;
};
// As if it were typed in the address bar.
struct Search {
    std::string words;
    template<typename Wire> void fields(Wire& wire) { wire(words); }
    bool operator==(Search const&) const = default;
};
struct GoInHistory {
    std::int32_t steps = 0;
    template<typename Wire> void fields(Wire& wire) { wire(steps); }
    bool operator==(GoInHistory const&) const = default;
};
struct DockExtension {
    std::string id;
    template<typename Wire> void fields(Wire& wire) { wire(id); }
    bool operator==(DockExtension const&) const = default;
};
// Files chosen by the reader. A file input's ask has a number, which comes
// back with the answer (news::FilesChosen), and what its attributes say; the
// browser's own pages say only what for, and the window knows the rest.
struct ChooseFiles {
    enum class For : std::uint8_t { Input, BookmarksFile, DownloadsFolder, Extension, ExtensionFolder, Wallpaper, WallpaperFolder };
    struct Filter {
        std::string name;
        std::vector<std::string> patterns;
        std::vector<std::string> mime_types;
        template<typename Wire> void fields(Wire& wire) { wire(name, patterns, mime_types); }
        bool operator==(Filter const&) const = default;
    };
    For what = For::Input;
    std::uint64_t number = 0;
    bool multiple = false;
    bool directory = false;
    std::vector<Filter> filters {};
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(what, For::WallpaperFolder);
        wire(number, multiple, directory, filters);
    }
    bool operator==(ChooseFiles const&) const = default;
};
// A tab beside the page's own. What ties it to the page that opened it
// (window.open) is left with the page's engine, and named here by its number
// there: no page can name another's.
struct OpenTabBeside {
    struct Form {
        std::string content_type;
        std::vector<std::uint8_t> body;
        std::string origin;
        template<typename Wire> void fields(Wire& wire) { wire(content_type, body, origin); }
        bool operator==(Form const&) const = default;
    };
    std::string container;
    std::string address;
    bool to_front = false;
    std::uint64_t link = 0; // 0: none
    std::optional<Form> form;
    std::string by; // who sends it there (SentBy)
    bool by_opaque = false;
    std::optional<std::string> by_referrer = std::nullopt;
    template<typename Wire> void fields(Wire& wire) { wire(container, address, to_front, link, form, by, by_opaque, by_referrer); }
    bool operator==(OpenTabBeside const&) const = default;
};
// A camera, a microphone or a screen for the page's site; the reader's answer
// comes back under the number (news::CaptureAnswer).
struct AskCapture {
    std::uint64_t number = 0;
    std::string site;
    bool camera = false;
    bool microphone = false;
    bool display = false;
    template<typename Wire> void fields(Wire& wire) { wire(number, site, camera, microphone, display); }
    bool operator==(AskCapture const&) const = default;
};
// The document that asked is gone, and its question with it.
struct CaptureGone {
    std::uint64_t number = 0;
    template<typename Wire> void fields(Wire& wire) { wire(number); }
    bool operator==(CaptureGone const&) const = default;
};
// A drag that began in the page has left the window.
struct StartDragOut {
    DragData data;
    bool copy = false;
    bool move = false;
    template<typename Wire> void fields(Wire& wire) { wire(data, copy, move); }
    bool operator==(StartDragOut const&) const = default;
};
// A call of the extension API that is the window's to answer, over the bus.
struct ExtensionCall {
    std::uint64_t caller = 0;
    std::uint64_t reply = 0;
    std::string method;
    std::string arguments;
    template<typename Wire> void fields(Wire& wire) { wire(caller, reply, method, arguments); }
    bool operator==(ExtensionCall const&) const = default;
};
// Where a menu was opened (ext::MenuPlace).
struct MenuPlace {
    std::string page;
    std::optional<std::string> link;
    std::optional<std::string> picture;
    std::string selection;
    bool editable = false;
    template<typename Wire> void fields(Wire& wire) { wire(page, link, picture, selection, editable); }
    bool operator==(MenuPlace const&) const = default;
};
// An extension's row in the page's menu was chosen.
struct ExtensionRowChosen {
    std::string extension;
    std::string row;
    MenuPlace place;
    template<typename Wire> void fields(Wire& wire) { wire(extension, row, place); }
    bool operator==(ExtensionRowChosen const&) const = default;
};
// An injection has come to the page, which answers for it from here on.
struct InjectionTaken {
    std::uint64_t reply = 0;
    template<typename Wire> void fields(Wire& wire) { wire(reply); }
    bool operator==(InjectionTaken const&) const = default;
};

// A file dropped on the page, which the page had no use for: to be shown in
// its place.
struct ShowDropped {
    std::uint64_t number = 0; // chosen::File
    template<typename Wire> void fields(Wire& wire) { wire(number); }
    bool operator==(ShowDropped const&) const = default;
};

// The page may be left for an address, or for another entry of the tab's
// history, that a page of its kind does not show (Impl::PageKind): the window
// gives the tab an engine of the other kind, which goes on from there. With it
// what the tab's sites keep in sessionStorage, for when the tab comes back.
// And the documents of its history that the page has, as bytes that only a
// page opens (begin::encode_entry): the window gives them back with the tab.
struct GoElsewhere {
    struct Area {
        std::string origin;
        std::vector<std::pair<std::string, std::string>> items;
        template<typename Wire> void fields(Wire& wire)
        {
            std::vector<std::string> words;
            for (auto const& [key, value] : items) {
                words.push_back(key);
                words.push_back(value);
            }
            wire(origin, words);
            if constexpr (Wire::reads) {
                if (words.size() % 2 != 0)
                    return wire.refuse();
                items.clear();
                for (std::size_t i = 0; i + 1 < words.size(); i += 2)
                    items.emplace_back(std::move(words[i]), std::move(words[i + 1]));
            }
        }
        bool operator==(Area const&) const = default;
    };
    std::optional<news::Load> load; // or, with none, by so many steps:
    std::int32_t steps = 0;
    std::vector<Area> session;
    struct Kept {
        std::uint64_t page = 0; // HistoryEntry::page
        std::vector<std::uint8_t> entry;
        template<typename Wire> void fields(Wire& wire) { wire(page, entry); }
        bool operator==(Kept const&) const = default;
    };
    // Of an address whose load failed: the reader is warned of it, by a page
    // of the browser's own, which has the way on.
    enum class Warning : std::uint8_t {
        Failed, // as its error says: its certificate did not check out
        PlainHttp, // it was asked for over HTTPS because the reader wants that everywhere
    };
    std::optional<Warning> warning = std::nullopt;
    std::vector<Kept> pages = {};
    template<typename Wire> void fields(Wire& wire)
    {
        wire(load, steps, session, pages);
        bool warns = warning.has_value();
        wire(warns);
        if (!warns)
            return;
        Warning what = warning.value_or(Warning::Failed);
        wire.word(what, Warning::PlainHttp);
        warning = what;
    }
    bool operator==(GoElsewhere const&) const = default;
};

// What the page's window does to the one it opened, or to the one that opened
// it, when that one's page is in another process.
struct DoToWindow {
    std::uint64_t engine = 0; // the link's name (bindings::OpenerLinkName)
    std::uint64_t number = 0;
    bindings::WindowDeed is;
    template<typename Wire> void fields(Wire& wire) { wire(engine, number, is); }
    bool operator==(DoToWindow const&) const = default;
};

// A frame of the page's was to show a document of another site, which the
// window has kept (net::FetchResult::handed): the window makes a page for it,
// in that site's process, and shows it in the frame's place. What the page
// says of the frame is its own business and none of the document's: the
// page's number for it (which the frame keeps through every document), its
// name, the sandboxing flags its documents are made with, and the origins of
// the documents of this page that it lies inside, the nearest first.
struct FrameGoes {
    std::uint64_t frame = 0;
    std::uint64_t handed = 0;
    std::string name;
    std::uint32_t sandbox = 0;
    std::vector<std::string> inside;
    template<typename Wire> void fields(Wire& wire) { wire(frame, handed, name, sandbox, inside); }
    bool operator==(FrameGoes const&) const = default;
};
// What the window that holds such a frame does to the frame's own, or the
// frame's to the one that holds it. From the page that holds it, `frame` is
// the frame. From the page in the frame it is whom it is done to: 0 the
// window that holds the frame, 1 the tab's page.
struct DoToFrame {
    std::uint64_t frame = 0;
    bindings::WindowDeed is;
    template<typename Wire> void fields(Wire& wire) { wire(frame, is); }
    bool operator==(DoToFrame const&) const = default;
};
// The frame has no page of its own anymore: it is gone, or shows a document
// of the page's own again.
struct FrameOver {
    std::uint64_t frame = 0;
    template<typename Wire> void fields(Wire& wire) { wire(frame); }
    bool operator==(FrameOver const&) const = default;
};

// What the reader did with the pointer or the wheel over one of the page's
// frames whose document is a page of its own: the page, which knows what of
// its own lies over the frame, says that it fell on the frame, and the
// window gives it to the page there. `input` is what the window told this
// page (a news::PageNews, as it came): the window passes on only what it
// sent itself, and only where it fell in the frame's place. `takes_keys`:
// a press, after which what the reader types is the frame's (which the
// window sends there itself, and this page never sees).
struct ToFrame {
    std::uint64_t frame = 0;
    std::vector<std::uint8_t> input;
    bool takes_keys = false;
    template<typename Wire> void fields(Wire& wire) { wire(frame, input, takes_keys); }
    bool operator==(ToFrame const&) const = default;
};

using PageAsk = std::variant<Plain, AskWhereToSave, FocusToolbar, OpenDevtools, DevtoolsView, DragAnswer, DragData, PasteKey, OpenTab, PutOnTheme,
    SetThemePresets, SetContainers, MayNotify, SetNotificationSite, ShowNotice, CloseNotice, BringForward, ForgetZoom, MayAskAgain,
    StepZoom, LeaveAnswer, PreviewDownloadBar, WriteClipboard, Search, GoInHistory, DockExtension, ChooseFiles, OpenTabBeside, AskCapture,
    CaptureGone, StartDragOut, ExtensionCall, ExtensionRowChosen, InjectionTaken, ShowDropped, GoElsewhere, DoToWindow, FrameGoes, DoToFrame,
    FrameOver, ToFrame>;

// Whether only the browser's own pages have a reason to ask it — its settings,
// its themes, its add-ons: the window does not do it for a page of the web.
bool is_for_own_pages(PageAsk const& ask);

std::vector<std::uint8_t> encode(PageAsk const& ask);
// Nothing, unless the bytes are one whole message and no more.
std::optional<PageAsk> decode(std::uint8_t const* bytes, std::size_t size);

}
