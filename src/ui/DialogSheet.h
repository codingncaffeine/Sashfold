#pragma once

// The sheet a page's question is shown on (ui/PageDialogs.h): anchored
// under the toolbar, over the page of the tab that asked, and modal to that
// tab alone. It says who asks — the site, or "This page" for one that is no
// site's — so that nothing the page writes can pass for the browser's own
// words; then the page's message, and for prompt() a field. Signing in to a
// site has two, for the user name and the password, which is never shown.
//
// Keyboard: Enter is the default button and Escape the one that declines
// (an alert has one button, which both press); Tab and Shift+Tab go round
// the field, the box and the buttons; Space presses what has the focus. The
// field edits as the address bar does: words with Ctrl, a selection with
// Shift, and the clipboard's chords.

#include "core/Bitmap.h"
#include "dom/Forms.h"
#include "platform/Input.h"
#include "ui/KeySheet.h"
#include "ui/PageDialogs.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::ui {

// What the reader did, for the window to carry out.
struct DialogSheetAction {
    enum class Kind : std::uint8_t { None, Answer, Copy, Paste };
    Kind kind = Kind::None;
    PageDialogAnswer answer;
    std::string text; // to copy
};

class DialogSheet {
public:
    // Brought to `open`: a question new to it starts with the focus on the
    // field, or on the default button.
    void update(PageDialogs::Open const& open);
    std::uint64_t id() const { return m_open.id; }

    // Laid out under the toolbar: its left edge at `anchor_x`, inside `area`
    // (the window's content, device px). A message too long for the area is
    // cut where the room ends.
    void layout(Rect const& area, int anchor_x, KeySheetLook const& look);
    void paint(Bitmap& target) const;
    Rect bounds() const { return m_box; }

    void mouse_move(int x, int y);
    DialogSheetAction mouse_down(int x, int y, bool extend);
    void mouse_up() { m_dragging = false; }
    // A key the sheet takes (true), with what it did.
    bool key(platform::KeyEvent const& key, DialogSheetAction& action);
    void text(char32_t code_point);
    void insert(std::u32string_view text); // from the clipboard

    // What it says, as a reader is told it: the title, the message's lines,
    // the buttons' words.
    std::u32string title() const;
    std::u32string message() const;
    std::vector<std::pair<std::string, Rect>> controls() const; // "ok", "cancel", "field", "password", "silence"
    std::u32string control_label(std::string_view name) const;
    std::string focus_name() const;
    std::string field_text() const;
    std::size_t password_length() const { return m_fields[1].text.size(); }
    bool silences() const { return m_silence; }

private:
    enum class Stop : std::uint8_t { Field, Password, Silence, Cancel, Accept };
    std::vector<Stop> stops() const;
    bool asks_yes_or_no() const { return m_open.dialog.kind != PageDialog::Kind::Alert; }
    std::u32string label(Stop stop) const;
    DialogSheetAction answered(bool accepted) const;
    DialogSheetAction press(Stop stop);
    // What is typed into: the place of a prompt's text or the user name's,
    // and the password's.
    struct Field {
        std::u32string text;
        dom::forms::TextSelection selection;
        float scroll = 0; // how far its text is moved to the left
    };
    static bool is_field(Stop stop) { return stop == Stop::Field || stop == Stop::Password; }
    bool signs_in() const { return m_open.dialog.kind == PageDialog::Kind::SignIn; }
    bool has_fields() const { return signs_in() || m_open.dialog.kind == PageDialog::Kind::Prompt; }
    Field& field() { return m_fields[m_focus == Stop::Password ? 1 : 0]; }
    Field const& field() const { return m_fields[m_focus == Stop::Password ? 1 : 0]; }
    std::u32string shown(Stop stop) const; // a field's text, a password's as dots
    Rect box_of(Stop stop) const;
    std::size_t offset_at(int x) const;
    std::pair<std::size_t, std::size_t> selected() const;
    void put(std::u32string_view text);
    void keep_caret_in_view();

    PageDialogs::Open m_open;
    Field m_fields[2];
    bool m_silence = false;
    bool m_dragging = false;
    Stop m_focus = Stop::Accept;
    std::optional<Stop> m_hover;

    KeySheetLook m_look;
    Rect m_box;
    Rect m_title_box;
    std::vector<std::u32string> m_lines;
    int m_message_y = 0;
    int m_line_height = 0;
    std::vector<std::pair<Stop, Rect>> m_boxes;
};

}
