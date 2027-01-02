#pragma once

// What the window tells the one page it is for: what the reader does to it —
// the pointer, the keys, a drag — and where it is to go. They are among the
// messages of ui/PageNews.h and cross as those do. A point is in the frame
// of the page's own.

#include "bindings/Away.h"
#include "core/Wire.h"
#include "platform/Input.h"
#include "ui/ChosenFiles.h"
#include "ui/Theme.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::ui::news {

struct HeldKeys {
    bool ctrl = false;
    bool shift = false;
    bool alt = false;
    template<typename Wire> void fields(Wire& wire) { wire(ctrl, shift, alt); }
    bool operator==(HeldKeys const&) const = default;
};
// What is on the clipboard, for a page that is to paste it.
struct Clipboard {
    std::string text;
    std::string html;
    std::vector<std::uint8_t> png;
    template<typename Wire> void fields(Wire& wire) { wire(text, html, png); }
    bool operator==(Clipboard const&) const = default;
};
// A kind of data by its name, and the data.
struct Datum {
    std::string type;
    std::string data;
    template<typename Wire> void fields(Wire& wire) { wire(type, data); }
    bool operator==(Datum const&) const = default;
};
// Who sends the page somewhere (SentBy).
struct Sender {
    std::string address;
    bool opaque = false;
    std::optional<std::string> referrer = std::nullopt;
    template<typename Wire> void fields(Wire& wire) { wire(address, opaque, referrer); }
    bool operator==(Sender const&) const = default;
};

// What needs no more words.
struct Act {
    enum class What : std::uint8_t {
        DragLeftWindow, // one that began in the page
        CancelDrag, // the same, which ended elsewhere in the window
        DragLeft, // one from outside
        CopySelection,
        StartPicking,
        LeaveFullscreen,
        StopRecording,
        ScrollToMatch,
        RefreshBookmarks,
        RefreshDownloads,
        RefreshNewTab,
        RefreshSettings,
        Render,
        ShowKept,
        StopLoading,
        Redraw,
    };
    What what = What::Redraw;
    template<typename Wire> void fields(Wire& wire) { wire.word(what, What::Redraw); }
    bool operator==(Act const&) const = default;
};
// (-1, -1): it has left the page. `held`: a button that went down on the page
// is down still, and what it drags follows.
struct PointerMoved {
    std::int32_t x = 0;
    std::int32_t y = 0;
    bool held = false;
    template<typename Wire> void fields(Wire& wire) { wire(x, y, held); }
    bool operator==(PointerMoved const&) const = default;
};
struct PointerPressed {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t button = 0;
    HeldKeys keys;
    std::optional<bool> can_paste; // said where the press opens a menu
    template<typename Wire> void fields(Wire& wire) { wire(x, y, button, keys, can_paste); }
    bool operator==(PointerPressed const&) const = default;
};
struct PointerReleased {
    std::int32_t button = 0;
    template<typename Wire> void fields(Wire& wire) { wire(button); }
    bool operator==(PointerReleased const&) const = default;
};
struct Wheel {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t notches = 0;
    HeldKeys keys;
    std::optional<std::uint64_t> step; // which of the steps the window counts (Impl::note_wheel)
    template<typename Wire> void fields(Wire& wire) { wire(x, y, notches, keys, step); }
    bool operator==(Wheel const&) const = default;
};
struct ScrollPixels {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t across = 0;
    std::int32_t down = 0;
    std::uint64_t step = 0;
    template<typename Wire> void fields(Wire& wire) { wire(x, y, across, down, step); }
    bool operator==(ScrollPixels const&) const = default;
};
// The wheel with Ctrl held, in notches or in pixels.
struct ZoomAt {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t amount = 0;
    bool pixels = false;
    template<typename Wire> void fields(Wire& wire) { wire(x, y, amount, pixels); }
    bool operator==(ZoomAt const&) const = default;
};
struct KeyPressed {
    platform::Key key = platform::Key::None;
    std::uint32_t letter = 0;
    std::uint32_t produced = 0;
    HeldKeys keys;
    std::optional<bool> can_paste; // said where the key opens a menu
    bool pastes = false; // `clipboard` is what there was to paste: nothing, maybe
    std::optional<Clipboard> clipboard;
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(key, platform::Key::Letter);
        wire(letter, produced, keys, can_paste, pastes, clipboard);
    }
    bool operator==(KeyPressed const&) const = default;
};
struct Paste {
    bool read = false; // as KeyPressed::pastes; not, where the page reads the clipboard itself
    std::optional<Clipboard> clipboard;
    template<typename Wire> void fields(Wire& wire) { wire(read, clipboard); }
    bool operator==(Paste const&) const = default;
};
struct Typed {
    std::uint32_t code_point = 0;
    template<typename Wire> void fields(Wire& wire) { wire(code_point); }
    bool operator==(Typed const&) const = default;
};
// An input method's text: still being made, or done.
struct Composed {
    std::string text;
    bool done = false;
    template<typename Wire> void fields(Wire& wire) { wire(text, done); }
    bool operator==(Composed const&) const = default;
};
// The focus comes into the page from the toolbar.
struct FocusEntered {
    bool backward = false;
    template<typename Wire> void fields(Wire& wire) { wire(backward); }
    bool operator==(FocusEntered const&) const = default;
};
struct OpenMenu {
    std::int32_t x = 0;
    std::int32_t y = 0;
    bool regardless = false; // of what the page says to it
    template<typename Wire> void fields(Wire& wire) { wire(x, y, regardless); }
    bool operator==(OpenMenu const&) const = default;
};
struct Find {
    bool open = false;
    std::string words;
    bool anew = false; // from the first match on
    template<typename Wire> void fields(Wire& wire) { wire(open, words, anew); }
    bool operator==(Find const&) const = default;
};
struct FindStep {
    std::int32_t direction = 0;
    template<typename Wire> void fields(Wire& wire) { wire(direction); }
    bool operator==(FindStep const&) const = default;
};
// A drag from outside the window: what it has, where it is, its end here.
struct DragEntered {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::vector<std::string> types;
    std::vector<chosen::File> files;
    template<typename Wire> void fields(Wire& wire) { wire(x, y, types, files); }
    bool operator==(DragEntered const&) const = default;
};
struct DragMoved {
    std::int32_t x = 0;
    std::int32_t y = 0;
    template<typename Wire> void fields(Wire& wire) { wire(x, y); }
    bool operator==(DragMoved const&) const = default;
};
struct DragDropped {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::vector<Datum> data;
    template<typename Wire> void fields(Wire& wire) { wire(x, y, data); }
    bool operator==(DragDropped const&) const = default;
};
// What came of a drag that left the window (asks::StartDragOut).
struct DragOutEnded {
    std::string effect;
    template<typename Wire> void fields(Wire& wire) { wire(effect); }
    bool operator==(DragOutEnded const&) const = default;
};

// --- Where the page goes ---

// Impl::queue: an address loaded, as the window's `sent`th to this page.
struct Load {
    enum class How : std::uint8_t { Push, Replace, Reload };
    struct Form {
        std::string content_type;
        std::vector<std::uint8_t> body;
        std::string origin;
        template<typename Wire> void fields(Wire& wire) { wire(content_type, body, origin); }
        bool operator==(Form const&) const = default;
    };
    std::string address;
    How how = How::Push;
    bool https_first = false;
    std::optional<Form> form;
    bool typed = false;
    Sender by;
    std::uint64_t sent = 0;
    // The document is on its way already: another site's page was led to it,
    // and the window keeps it under this number for the page of its own site
    // (loading::HandedOver). `over_http`: it did not answer over HTTPS.
    std::uint64_t handed = 0;
    bool over_http = false;
    // What the page that was led there says of how, for the extensions.
    bool form_sent = false;
    bool by_script = false;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(address);
        wire.word(how, How::Reload);
        wire(https_first, form, typed, by, sent, handed, over_http, form_sent, by_script);
    }
    bool operator==(Load const&) const = default;
};
// What the window its page opened, or that opened it, does to the page's own,
// from another process.
struct DoneToWindow {
    std::uint64_t engine = 0; // the link's name (bindings::OpenerLinkName)
    std::uint64_t number = 0;
    bindings::WindowDeed is;
    template<typename Wire> void fields(Wire& wire) { wire(engine, number, is); }
    bool operator==(DoneToWindow const&) const = default;
};
// What was done to a frame's window by the one that holds it, or the other
// way (asks::DoToFrame): to the page that holds the frame, `frame` is the
// frame it came from; to the page in the frame, who did it: 0 the window that
// holds the frame, 1 the tab's page.
struct DoneToFrame {
    std::uint64_t frame = 0;
    bindings::WindowDeed is;
    template<typename Wire> void fields(Wire& wire) { wire(frame, is); }
    bool operator==(DoneToFrame const&) const = default;
};
// To the page that holds a frame whose document is a page of its own: that
// page has loaded (its load is the frame's), or there is none to be had
// (the site refuses to be framed, or its process ended).
struct FrameIs {
    std::uint64_t frame = 0;
    bool loaded = false;
    template<typename Wire> void fields(Wire& wire) { wire(frame, loaded); }
    bool operator==(FrameIs const&) const = default;
};
// Where the page at the other side of a link is now, and how it stands.
struct LinkIs {
    std::uint64_t engine = 0;
    std::uint64_t number = 0;
    bool away = false; // in another process than this page
    bool severed = false;
    bool disowned = false;
    template<typename Wire> void fields(Wire& wire) { wire(engine, number, away, severed, disowned); }
    bool operator==(LinkIs const&) const = default;
};
// The same as if its link were followed: a fragment of the page is scrolled to.
struct Open {
    std::string address;
    Sender by;
    template<typename Wire> void fields(Wire& wire) { wire(address, by); }
    bool operator==(Open const&) const = default;
};
struct GoBy {
    std::int32_t steps = 0;
    template<typename Wire> void fields(Wire& wire) { wire(steps); }
    bool operator==(GoBy const&) const = default;
};
struct Reload {
    std::uint64_t sent = 0;
    template<typename Wire> void fields(Wire& wire) { wire(sent); }
    bool operator==(Reload const&) const = default;
};
struct BecomeNewTab {
    std::string container;
    template<typename Wire> void fields(Wire& wire) { wire(container); }
    bool operator==(BecomeNewTab const&) const = default;
};
struct ShowInternal {
    std::string html;
    std::string address;
    std::string status;
    template<typename Wire> void fields(Wire& wire) { wire(html, address, status); }
    bool operator==(ShowInternal const&) const = default;
};

// --- Its tab ---

struct Shown { // it is the page in front, or no longer
    bool shown = false;
    template<typename Wire> void fields(Wire& wire) { wire(shown); }
    bool operator==(Shown const&) const = default;
};
struct Status {
    std::string words;
    template<typename Wire> void fields(Wire& wire) { wire(words); }
    bool operator==(Status const&) const = default;
};
struct MayClose { // answered by asks::LeaveAnswer
    bool with_window = false;
    template<typename Wire> void fields(Wire& wire) { wire(with_window); }
    bool operator==(MayClose const&) const = default;
};
struct NotificationAnswered {
    std::string site;
    std::string state;
    template<typename Wire> void fields(Wire& wire) { wire(site, state); }
    bool operator==(NotificationAnswered const&) const = default;
};
struct NoticeEvent {
    std::uint64_t id = 0; // the page's
    std::string type;
    std::string token;
    template<typename Wire> void fields(Wire& wire) { wire(id, type, token); }
    bool operator==(NoticeEvent const&) const = default;
};
struct SignInFlow { // the sign-in an extension opened the tab for
    std::uint64_t number = 0;
    template<typename Wire> void fields(Wire& wire) { wire(number); }
    bool operator==(SignInFlow const&) const = default;
};
struct ExtensionOverPage { // one has started, or stopped, while the page is open
    std::string id;
    bool starts = false;
    template<typename Wire> void fields(Wire& wire) { wire(id, starts); }
    bool operator==(ExtensionOverPage const&) const = default;
};

struct ThemeIs {
    Theme theme;
    template<typename Wire> void fields(Wire& wire) { wire(theme); }
    bool operator==(ThemeIs const&) const = default;
};

// --- What an extension asks of the page (answered over the bus) ---

struct FramesAsked { // Impl::FramesQuery
    std::optional<std::int64_t> frame;
    std::string document;
    bool one = false;
    bool chrome = false;
    std::uint64_t tab = 0;
    std::uint64_t to = 0;
    std::uint64_t reply = 0;
    template<typename Wire> void fields(Wire& wire) { wire(frame, document, one, chrome, tab, to, reply); }
    bool operator==(FramesAsked const&) const = default;
};
struct Inject { // Impl::Injection; taken is said back (asks::InjectionTaken)
    struct Script {
        std::string source;
        std::string name;
        template<typename Wire> void fields(Wire& wire) { wire(source, name); }
        bool operator==(Script const&) const = default;
    };
    struct Sheet {
        std::string key;
        std::string text;
        std::string base;
        bool user = false;
        bool ahead = false;
        template<typename Wire> void fields(Wire& wire) { wire(key, text, base, user, ahead); }
        bool operator==(Sheet const&) const = default;
    };
    std::string extension;
    std::vector<Script> scripts;
    std::vector<Sheet> sheets;
    bool sheets_off = false;
    bool main_world = false;
    std::optional<std::string> user_world;
    bool tabs_api = false;
    bool match_blank = false;
    bool all_frames = false;
    bool at_start = false;
    std::vector<std::int64_t> frames;
    std::vector<std::string> documents;
    std::uint64_t tab = 0;
    std::string pressed_for;
    std::uint64_t to = 0;
    std::uint64_t reply = 0;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(extension, scripts, sheets, sheets_off, main_world, user_world, tabs_api, match_blank, all_frames, at_start, frames, documents, tab, pressed_for, to,
            reply);
    }
    bool operator==(Inject const&) const = default;
};

}
