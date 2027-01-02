#pragma once

// What a page says of itself at the end of a turn: which page is there and
// what is on its way, the words at its foot, the shape of the pointer, what
// it asks of the window. It crosses as bytes (core/Wire.h), and what is read
// is held to what the window can use without harm: an address is parsed
// again, and no place or count is past what its sums can take.

#include "bindings/Realm.h"
#include "platform/Input.h"
#include "ui/Bookmarks.h"
#include "ui/Browser.h"
#include "ui/ControlPickers.h"
#include "ui/FieldMessage.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sashfold::ui::said {

// Which page is there, and what is on its way.
struct Where {
    std::vector<HistoryEntry> history; // as the page's, without the pages' bytes (bare)
    std::size_t index = 0;
    bool navigating = false; // a load on its way that has not reached the tab
    std::string load_address; // where that load goes
    std::uint64_t loads_heard = 0; // Tab::loads_heard
    std::uint64_t loads_begun = 0;
    bool operator==(Where const& other) const;
};

// What of an entry the window is told. What its page is made of stays with
// the page, and so does what the way past a warning page takes.
HistoryEntry bare(HistoryEntry const& entry);

// Where a frame whose document is a page of its own shows in the page's
// picture, which is open there: what is seen of the frame (`rect`) and the
// whole of its box (`drawn`), in the page's part of the window. `number` is
// the page's for the frame (asks::FrameGoes).
struct FramePlace {
    std::uint64_t number = 0;
    Rect rect;
    Rect drawn;
    template<typename Wire> void fields(Wire& wire) { wire(number, rect, drawn); }
    bool operator==(FramePlace const&) const = default;
};

struct Said : Where {
    std::string status;
    // The page's icon, when it is another than the last said (said_icon).
    std::optional<std::vector<std::uint8_t>> icon;
    std::string favicon_key;
    bool fullscreen = false; // an element of the page is shown full screen
    bindings::CaptureUse recording;
    bool modal = false; // a menu of the page's is open, or its link hints: the keys are its
    bool menu_open = false;
    std::string find_status; // "3 of 12", for the bar the shell draws
    Browser::WindowRequest window_request = Browser::WindowRequest::None;
    // The reader's, when the page about them changed them. That page is the
    // browser's own and stays in its process: they are not in the bytes.
    std::optional<Bookmarks> bookmarks;
    std::vector<std::vector<std::uint8_t>> requests; // each an asks::PageAsk
    // A popup's page: how far across and down its document reaches, as
    // it is laid out now, and the room it was laid out in.
    int wanted_width = 0;
    int wanted_height = 0;
    // What the window's loop reads of the page in front every turn, said
    // by a page that has a thread of its own once it has laid itself
    // out: the pointer's shape over it, the caret of its focused field
    // (in the page's own frame), what it has counted, whether it is
    // loading.
    platform::Cursor cursor = platform::Cursor::Arrow;
    std::optional<Rect> text_input_area;
    std::optional<FieldMessage> field_message;
    std::optional<PickerTold> picker;
    Profile profile;
    Browser::EngineAccount account;
    bool loading = false;
    bool guards_leaving = false; // Realm::guards_leaving
    std::vector<FramePlace> frames; // as the page was last painted
};

std::vector<std::uint8_t> encode(Where const& where);
std::vector<std::uint8_t> encode(Said const& said);
// Nothing, unless the bytes are one whole message and no more, and make sense.
std::optional<Where> decode_where(std::uint8_t const* bytes, std::size_t size);
std::optional<Said> decode_said(std::uint8_t const* bytes, std::size_t size);

}
