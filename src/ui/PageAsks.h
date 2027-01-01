#pragma once

// What a page asks of the window it is shown in: only the window opens tabs,
// puts a theme on or writes the clipboard. Each is a message of plain values
// that can cross from another process as bytes (core/Wire.h), and what comes
// of it is the window's to decide: it holds nothing a page could reach the
// window's own things through. Which tab asks is not in the message, since
// the window knows whom it hears.
//
// The order of PageAsk is the wire's: a new message goes at its end.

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
struct AddThemePreset {
    news::ThemePresets::One preset;
    template<typename Wire> void fields(Wire& wire) { wire(preset); }
    bool operator==(AddThemePreset const&) const = default;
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

using PageAsk = std::variant<Plain, AskWhereToSave, FocusToolbar, OpenDevtools, DevtoolsView, DragAnswer, DragData, PasteKey, OpenTab, PutOnTheme,
    AddThemePreset, SetThemePresets, SetContainers, MayNotify, SetNotificationSite, ShowNotice, CloseNotice, BringForward, ForgetZoom, MayAskAgain,
    StepZoom, LeaveAnswer, PreviewDownloadBar, WriteClipboard, Search, GoInHistory, DockExtension>;

std::vector<std::uint8_t> encode(PageAsk const& ask);
// Nothing, unless the bytes are one whole message and no more.
std::optional<PageAsk> decode(std::uint8_t const* bytes, std::size_t size);

}
