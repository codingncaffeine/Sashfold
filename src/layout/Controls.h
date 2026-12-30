#pragma once

// Form controls as the page shows them: which elements are controls, the
// kind each one is, and the value, checkedness and caption each carries —
// from the live state the shell keeps while the user types and clicks,
// else from the markup's defaults. Layout draws from this, and the shell's
// submission reads the same answers.

#include "dom/Forms.h"
#include "layout/DateField.h"
#include "layout/MediaControls.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sashfold::css {
struct ComputedStyle;
}

namespace sashfold::dom {
class Document;
class Element;
}

namespace sashfold::layout {

enum class ControlKind : std::uint8_t {
    Text, // input: text, search, url, email, tel, number, and the types this engine does not know
    Password,
    Checkbox,
    Radio,
    Submit, // input type=submit or image, and <button> without another type
    Button, // input type=button or reset, <button type=button|reset>
    Select,
    TextArea,
    Hidden, // submitted, never drawn
    File,
    Range, // a slider
    Color, // a well showing its color
    Date, // a date, month, week, time or date and time, typed part by part
    Progress, // <progress>
    Meter, // <meter>
};

ControlKind control_kind(dom::Element const& element);

// input (but hidden), button, select, textarea: the elements that act as
// controls.
bool is_control(dom::Element const& element);
// What layout draws as a control: one a reader works, or a progress bar or
// a meter, which only shows something.
bool is_widget(dom::Element const& element);

// A <button>: a control to activate, focus and submit, whose box is an
// ordinary inline-block that lays out and paints its children, as every
// engine's does. The other controls are drawn whole, from what they hold.
bool lays_out_contents(dom::Element const& element);

// Whether the engine draws a control's look: not under `appearance: none`,
// and not a bar whose border or background is the page's own (css-ui-4 §7.3).
bool drawn_natively(ControlKind kind, css::ComputedStyle const& style);

// Kinds that take typed text.
bool is_text_kind(ControlKind kind);

// What the user has done to a control since the page loaded.
struct ControlState {
    std::optional<std::string> value; // UTF-8; nullopt = the markup's default
    std::optional<bool> checked;
    // The selection in the value (code points), the caret at its focus;
    // nothing recorded is the caret at the start (HTML §4.10.18.6).
    std::optional<dom::forms::TextSelection> selection;
    // Where the control's text is scrolled to: a field's first code point
    // shown, a textarea's first line. Layout moves it to keep the caret in
    // view, and keeps it from one layout to the next.
    mutable std::size_t first_shown = 0;
    // A list box the reader has scrolled stays where it is; until then its
    // first chosen row is in view.
    bool scrolled = false;
    // The reader's edits, to undo and redo (Ctrl+Z, Ctrl+Y): the value and
    // selection before each; a run of typing is one step, which `coalescing`
    // names while it goes on. A value set by script lets the history go.
    struct Step {
        std::string value;
        dom::forms::TextSelection selection;
    };
    std::vector<Step> undo;
    std::vector<Step> redo;
    std::string coalescing;
    // Up and Down in a textarea keep to the column they started from.
    std::optional<float> goal_x;
    // The words of a text control's value that are misspelled, [start, end)
    // in code points, as the spell checker last found them.
    std::vector<std::pair<std::size_t, std::size_t>> misspelled;
    // A file input's chosen files, and a number that moves each time they
    // change (input.files stays the same object until it does).
    std::vector<dom::forms::ChosenFile> files;
    std::uint64_t files_version = 0;
    // A date or time field's parts as the reader has them, some perhaps
    // still to be filled in; one set by script lets them go.
    std::optional<DateEdit> date;

    dom::forms::TextSelection selection_in(std::size_t length) const
    {
        return selection.value_or(dom::forms::TextSelection {}).clamped(length);
    }
};

struct ControlStates {
    std::unordered_map<dom::Element const*, ControlState> states;
    dom::Element const* focused = nullptr;
    // The search box the pointer is over: its cross shows then.
    dom::Element const* search_under_pointer = nullptr;
    // An input method's composing text at a control's caret: shown there,
    // underlined, and not yet part of the value (UTF-8); the control it
    // belongs to, which is the focused one when it was set.
    std::string preedit;
    dom::Element const* preedit_owner = nullptr;
    // A text control the reader has edited since its value was last
    // committed, and the value it had before the first of those edits:
    // what tells, when the control loses the focus or Enter is pressed in
    // it, whether a change event is owed (HTML §4.10.5.5).
    dom::Element const* edited = nullptr;
    std::string value_before_edits;
    // The media elements' controls as the shell last wrote them (by
    // element): shared with the boxes laid out, which paint them as they
    // are now, so playback moving is a paint and not a layout.
    std::unordered_map<dom::Element const*, std::shared_ptr<MediaControlsView>> media;

    ControlState const* find(dom::Element const& element) const;
};

// The control's value (UTF-8): the live one, else the value attribute, a
// textarea's text, a select's selected option, or "on" for a checkbox or
// radio without a value.
std::string control_value(dom::Element const& element, ControlStates const* states);
bool control_checked(dom::Element const& element, ControlStates const* states);

// What is drawn: the value for text kinds, the caption for an input button
// (the value attribute, or Submit/Reset), the selected option's label for a
// select. A <button> has none: its children are what it shows.
std::string control_caption(dom::Element const& element, ControlStates const* states);

// A date or time field as it is shown: its parts, and whether seconds are
// among them (its step or its value has some).
DateEdit date_edit(dom::Element const& element, ControlStates const* states);
bool date_shows_seconds(dom::Element const& element, ControlStates const* states);

// What was chosen in a select since its markup was read, as the states have
// it (dom::forms::selected_options).
dom::forms::LiveChoice live_choice(ControlStates const* states);
std::vector<dom::Element const*> selected_options(dom::Element const& select, ControlStates const* states);

// A select's list as its drop-down or its box shows it: the options, the
// labels of the groups above theirs, and the lines between (an <hr>). A
// hidden option or group is not in it, nor one `shown` says is not.
struct SelectRow {
    std::string label;
    dom::Element const* element = nullptr; // the option, or the group a label is of
    dom::Element const* option = nullptr; // null for a group's label and for a line
    bool line = false;
    bool disabled = false;
    bool grouped = false; // an option under a group's label
    bool selected = false;
};
std::vector<SelectRow> select_rows(dom::Element const& select, ControlStates const* states,
    std::function<bool(dom::Element const&)> const& shown = {});

// The descendant text of an element, whitespace collapsed and trimmed.
std::string element_text(dom::Element const& element);

}
