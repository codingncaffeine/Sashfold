#pragma once

// What the messages of a page's line (ui/PageLine.h) carry where it is not
// one of the doors' own.

#include "a11y/Asked.h"
#include "auth/Client.h"
#include "gpu/MadePictures.h"
#include "platform/Print.h"
#include "ui/PageAsks.h"
#include "ui/PageDialogs.h"

#include "core/Bitmap.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::ui::line {

// What the reader wants of every page, which a process has one of.
struct Looks {
    bool dark = false;
    bool reduced_motion = false;
    float medium_font_size = 16;
    float minimum_font_size = 0;
    bool sans_serif_default = false;
    std::uint32_t families_changes = 0;
    std::array<std::string, 3> families;
    bool privacy_control = false;
    bool hardware_video = true;
    // The desktop's caret (platform::CaretBlink); -1 each where it does not blink.
    std::int32_t caret_half_ms = -1;
    std::int32_t caret_timeout_ms = -1;
    std::vector<std::string> languages; // what sites are asked for (net::languages)
    template<typename Wire> void fields(Wire& wire)
    {
        wire(dark, reduced_motion, medium_font_size, minimum_font_size, sans_serif_default, families_changes, families, privacy_control, hardware_video,
            caret_half_ms, caret_timeout_ms, languages);
    }
};

// A window that a page opened, and that page: by the page that made it
// (Engine::number) and its number there.
struct Link {
    std::uint64_t engine = 0;
    std::uint64_t number = 0;
    template<typename Wire> void fields(Wire& wire) { wire(engine, number); }
};
// One that a page begins with, and how it stands.
struct LinkWith {
    Link is;
    bool away = false; // the page at its other side is in another process
    bindings::OpenerLinkState state;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(is, away, state.opener_origin, state.opener_policy, state.severed, state.disowned, state.closed, state.opener_gone);
    }
};

struct LinkOver {
    Link of;
    bool opened = false; // the window that was opened is closed, or else the one that opened it
    template<typename Wire> void fields(Wire& wire) { wire(of, opened); }
};

struct Beginning {
    std::uint64_t number = 0; // Engine::number
    std::string container;
    std::optional<std::string> site; // Engine::site
    bool began_blank = false;
    bool follows = false; // Engine::follows
    bool shown = false;
    bool seen = false;
    Rect rect;
    float scale = 1;
    Looks looks;
    std::vector<std::uint8_t> page; // begin::Page
    std::vector<std::uint8_t> own_pages; // begin::OwnPages
    std::optional<double> clock; // where a script moves the pages' clock (Browser::set_clock)
    std::optional<LinkWith> opener; // what opened its tab
    std::vector<LinkWith> opened; // and what its tab's pages opened
    template<typename Wire> void fields(Wire& wire) { wire(number, container, site, began_blank, follows, shown, seen, rect, scale, looks, page, own_pages, clock, opener, opened); }
};

struct Turn {
    struct Zooms {
        std::map<std::string, int> sites;
        int normal = 0;
        template<typename Wire> void fields(Wire& wire) { wire(sites, normal); }
    };
    std::optional<std::vector<std::uint8_t>> news; // news::PageNews
    bool a_move = false; // of the pointer: the next takes its place
    Rect rect;
    float scale = 1;
    std::optional<Zooms> zooms;
    std::optional<double> clock; // as Beginning's
    template<typename Wire> void fields(Wire& wire) { wire(news, a_move, rect, scale, zooms, clock); }
};

struct Drawn {
    bool whole = false;
    std::vector<std::uint64_t> blocks; // the size of each beside it
    std::vector<std::uint8_t> bytes; // SaidDrawn
    template<typename Wire> void fields(Wire& wire) { wire(whole, blocks, bytes); }
};

struct Probe {
    std::string what;
    std::vector<std::string> with;
    template<typename Wire> void fields(Wire& wire) { wire(what, with); }
};
struct Probed {
    std::vector<std::string> is;
    template<typename Wire> void fields(Wire& wire) { wire(is); }
};

// Where a page's own menus and panel lie in its picture, for a test.
struct Lies {
    std::array<Rect, 5> boxes; // content, status, devtools, devtools_tree, devtools_styles
    std::vector<std::vector<Rect>> menus; // each: its box, then its rows
    template<typename Wire> void fields(Wire& wire) { wire(boxes, menus); }
};

struct Flag {
    bool is = false;
    template<typename Wire> void fields(Wire& wire) { wire(is); }
};

// Bytes, and the size of the block beside them if there is one.
struct WithBlock {
    std::vector<std::uint8_t> bytes;
    std::uint64_t block = 0;
    template<typename Wire> void fields(Wire& wire) { wire(bytes, block); }
};

struct Dialog {
    PageDialog is;
    template<typename Wire> void fields(Wire& wire)
    {
        // (A page asks no sign-in: that is the loader's.)
        wire.word(is.kind, PageDialog::Kind::Reload);
        wire(is.site, is.message, is.text, is.may_silence);
    }
};
struct DialogAnswer {
    PageDialogAnswer is;
    template<typename Wire> void fields(Wire& wire) { wire(is.accepted, is.text, is.silence); }
};

struct Key {
    std::string site;
    std::string origin;
    bool cross_origin = false;
    auth::Request request;
    template<typename Wire> void fields(Wire& wire) { wire(site, origin, cross_origin, request); }
};

// What a process of pages is told once, before its first page. The card is the
// one the window draws with, where a page may use it too: to paint on, and to
// leave a video's frames on.
struct Greeting {
    struct One {
        gpu::DeviceIdentity is;
        template<typename Wire> void fields(Wire& wire) { wire(is.device, is.driver); }
    };
    std::optional<One> paints;
    std::optional<One> takes;
    bool system_fonts = true;
    std::uint64_t memory_ceiling = 0; // in bytes, of the whole process; 0 is none
    std::uint64_t process = 0; // its number, which the ports it makes go by
    template<typename Wire> void fields(Wire& wire) { wire(paints, takes, system_fonts, memory_ceiling, process); }
};

struct SoundFormat {
    std::uint32_t rate = 0;
    std::uint32_t channels = 0;
    template<typename Wire> void fields(Wire& wire) { wire(rate, channels); }
};
struct Sound {
    enum class What : std::uint8_t { Look, Write, Pause, Volume, Flush };
    What what = What::Look;
    double value = 0; // of Pause (0 or 1) and Volume
    std::vector<std::uint8_t> samples; // floats, as this machine has them
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(what, What::Flush);
        wire(value, samples);
    }
};
struct SoundIs {
    bool ok = false;
    std::uint64_t took = 0; // frames
    std::uint64_t room = 0;
    bool timed = false; // AudioClock::valid
    double written = 0;
    double played = 0;
    double latency = 0;
    std::string error; // why it could not be opened
    template<typename Wire> void fields(Wire& wire) { wire(ok, took, room, timed, written, played, latency, error); }
};

struct Job {
    std::string title;
    std::vector<std::uint8_t> pdf;
    template<typename Wire> void fields(Wire& wire) { wire(title, pdf); }
};
struct JobIs {
    platform::PrintRequest::Outcome is = platform::PrintRequest::Outcome::Unavailable;
    template<typename Wire> void fields(Wire& wire)
    {
        std::uint8_t word = static_cast<std::uint8_t>(is);
        wire(word);
        if constexpr (Wire::reads) {
            if (word > static_cast<std::uint8_t>(platform::PrintRequest::Outcome::Unavailable))
                wire.refuse();
            else
                is = static_cast<platform::PrintRequest::Outcome>(word);
        }
    }
};

struct Picture {
    gpu::MadePictures::Kind kind = gpu::MadePictures::Kind::Colors;
    gpu::DeviceIdentity device;
    std::int32_t width = 0;
    std::int32_t height = 0;
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(kind, gpu::MadePictures::Kind::Chroma);
        wire(device.device, device.driver, width, height);
    }
};
struct PictureMade {
    std::uint64_t number = 0;
    std::uint64_t allocation_size = 0;
    std::uint32_t memory_type = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    template<typename Wire> void fields(Wire& wire) { wire(number, allocation_size, memory_type, width, height); }
};

// --- Extensions ---
// A script or a frame of an extension's in the page (ext::Context). Which tab
// it is in, and whether that is a private one, the window knows by itself.
struct Member {
    std::string extension;
    bool own_page = false; // a page of the extension's in a frame, and no script of its in the page's
    std::uint64_t frame = 0;
    std::string url;
    std::string origin;
    std::string document;
    bool user_script = false;
    template<typename Wire> void fields(Wire& wire) { wire(extension, own_page, frame, url, origin, document, user_script); }
};
struct Named {
    std::string document;
    std::string origin;
    template<typename Wire> void fields(Wire& wire) { wire(document, origin); }
};
struct Call {
    std::string method;
    std::string arguments;
    template<typename Wire> void fields(Wire& wire) { wire(method, arguments); }
};
struct CallIs { // ext::ApiAnswer
    std::string json = "null";
    std::string error;
    std::uint64_t pending = 0;
    template<typename Wire> void fields(Wire& wire) { wire(json, error, pending); }
};
struct Reply {
    std::uint64_t to = 0;
    std::uint64_t reply = 0;
    bool failed = false;
    std::string is; // the result as JSON, or what went wrong in words
    template<typename Wire> void fields(Wire& wire) { wire(to, reply, failed, is); }
};
struct Shows {
    std::string address;
    std::string title;
    bool loading = false;
    template<typename Wire> void fields(Wire& wire) { wire(address, title, loading); }
};
struct Navigates {
    std::string extension;
    std::string name; // of the webNavigation API
    std::string details; // JSON
    template<typename Wire> void fields(Wire& wire) { wire(extension, name, details); }
};
struct Row {
    std::string id;
    std::string label;
    bool separator = false;
    bool enabled = true;
    bool checked = false;
    std::vector<Row> under;
    template<typename Wire> void fields(Wire& wire)
    {
        typename Wire::Nested const nested(wire);
        wire(id, label, separator, enabled, checked, under);
    }
};
struct RowsOf {
    std::string extension;
    std::string name;
    std::vector<Row> rows;
    template<typename Wire> void fields(Wire& wire) { wire(extension, name, rows); }
};
struct Rows {
    std::vector<RowsOf> of;
    template<typename Wire> void fields(Wire& wire) { wire(of); }
};
struct File {
    std::string extension;
    std::string path;
    template<typename Wire> void fields(Wire& wire) { wire(extension, path); }
};
// A document as the system's assistive tools are to have it: its view
// (platform::AccessibleDocument::View), and the a11y::Change there is, if any.
struct TreeIs {
    std::vector<std::uint8_t> change;
    float scroll_x = 0;
    float scroll_y = 0;
    bool shown = false;
    bool loading = false;
    std::string url;
    std::string mime_type;
    std::string title;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(change, scroll_x, scroll_y, shown, loading, url, mime_type, title);
        if constexpr (Wire::reads) {
            if (!std::isfinite(scroll_x) || !std::isfinite(scroll_y))
                wire.refuse();
        }
    }
};
struct TreeQuestion {
    std::uint64_t number = 0;
    a11y::Question is;
    template<typename Wire> void fields(Wire& wire) { wire(number, is); }
};
struct TreeReply {
    std::uint64_t number = 0;
    a11y::Reply is;
    template<typename Wire> void fields(Wire& wire) { wire(number, is); }
};
struct FileIs {
    std::optional<std::vector<std::uint8_t>> bytes;
    template<typename Wire> void fields(Wire& wire) { wire(bytes); }
};

template<typename Value> std::vector<std::uint8_t> written(Value const& value)
{
    WireWriter writer;
    writer(value);
    return writer.take();
}
template<typename Value> std::optional<Value> read(std::vector<std::uint8_t> const& bytes)
{
    Value value;
    WireReader reader(bytes.data(), bytes.size());
    reader(value);
    return reader.whole() ? std::optional<Value>(std::move(value)) : std::nullopt;
}

}
