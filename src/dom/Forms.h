#pragma once
// The form controls' states (HTML §4.10, §4.16.3) as the tree and the
// document's live state give them: a control's type, value and checkedness,
// whether it is disabled, read-only or a candidate for constraint
// validation, and its validity (§4.10.20.1) — the flags ValidityState
// reports and the message validationMessage gives. One model, read by the
// selectors (:valid, :invalid, :in-range, :required...) and by the
// script interfaces (validity, checkValidity, the form's submission), so
// the two cannot disagree.
#include "dom/Dom.h"
#include "platform/HeldFile.h"

#include <cstdint>
#include <memory>
#include <vector>
#include <functional>
#include <optional>
#include <string>
#include <cstddef>
#include <string_view>
#include <utility>

namespace sashfold::dom::forms {

// The attribute lowercased, empty when absent.
std::string attribute_lower(Element const& element, std::string_view name);
// An input's type: its type attribute's keyword, "text" for none or one
// not known.
std::string input_type(Element const& element);
// The same for the text of a type attribute.
std::string input_type_of(std::string_view attribute);
bool takes_readonly(std::string const& type);
bool takes_placeholder(std::string const& type);
bool takes_required(std::string const& type);
// The nearest ancestor that is an element, or null.
Element const* element_parent(Element const& element);
bool disabled_by_fieldset(Element const& element);
bool can_be_disabled(Element const& element);
bool actually_disabled(Element const& element);
// An option's select: its nearest one, with no other option, hr, datalist
// or second optgroup between them (§4.10.10); null for an option of none.
Element const* select_of(Element const& option);
// A select's list of options (§4.10.7), in tree order.
std::vector<Element const*> select_options(Element const& select);
// An option's text, white space collapsed and scripts left out; its value,
// which is its value attribute or that text; and its label likewise.
std::string option_text(Element const& option);
// The text directly in an element, not what elements in it hold.
std::string child_text(Element const& element);
// CR and CRLF made LF.
std::string normalized_newlines(std::string_view text);
std::string option_value(Element const& option);
std::string option_label(Element const& option);
// How many rows a select shows: its size, else 4 with `multiple` and 1
// without. One that shows a single row and takes a single choice is a
// drop-down; the rest are list boxes.
int select_display_size(Element const& select);
bool is_list_box(Element const& select);
// A check box drawn as a switch, on or off and never between: one with the
// switch attribute.
bool is_switch(Element const& element);
// What has been chosen in a select since the markup was read: for an option
// whether it was selected or deselected, and for the select false when it
// was left with nothing selected on purpose; nothing where neither the
// reader nor a script has said.
using LiveChoice = std::function<std::optional<bool>(Element const&)>;
// The selected options in tree order: what was chosen, else what the markup
// has selected, else — in a drop-down — the first option not disabled.
std::vector<Element const*> selected_options(Element const& select, LiveChoice const& live);
// The same as the document's host keeps it.
std::vector<Element const*> selected_options(Element const& select);
// The states to write so that a select has exactly these options selected
// (the select's own state among them), for whoever keeps them.
std::vector<std::pair<Element const*, bool>> choose_options(Element const& select, std::vector<Element const*> const& chosen,
    LiveChoice const& live);
bool option_selected(Element const& option);
bool checkedness(Element const& element);
// A text control's value as the host keeps it, else as the tree says.
std::string control_value(Element const& element);
bool editing_host_editable(Element const& element);
bool read_write(Element const& element);
bool parse_number(std::string_view text, double& out);
// The rules for parsing floating-point number values (§2.3.4.3): the number
// a string starts with, past white space, whatever follows it. What the
// min, max and step attributes, a meter's and a progress bar's are read by.
std::optional<double> leading_number(std::string_view text);
std::optional<double> number_attribute(Element const& element, std::string_view name);
// The numbers an input's data list suggests (its list attribute), in order.
std::vector<double> suggested_numbers(Element const& input);
// The values its data list suggests, as they are written there.
std::vector<std::string> suggested_values(Element const& input);
// The best representation of a number as a floating-point number: the one
// ECMAScript writes.
std::string number_text(double value);
// Whether a number or range input's value is outside min/max; nothing for
// a control that has no range.
std::optional<bool> out_of_range(Element const& element);
bool plausible_email(std::string const& value);

// The form an element belongs to (§4.10.18.3): the one its form attribute
// names in its tree, else the one it is in.
Element const* form_owner(Element const& element);
// An email input's value with the domain of each address in it in ASCII
// (Punycode), as it is given to scripts and sent (§4.10.5.1.5).
std::string email_in_ascii(std::string const& value);

// Every radio button in the group of `radio` (§4.10.5.1.15): those of its
// name and its form in its tree; just itself unnamed.
template<typename Each>
void each_in_radio_group(Element const& radio, Each const& each)
{
    Attr const* const name = radio.find_attribute("name");
    if (!name || name->value.empty()) {
        each(radio);
        return;
    }
    Element const* const owner = form_owner(radio);
    auto const walk = [&](auto const& self, Node const& node) -> void {
        if (node.is_element()) {
            auto const& candidate = static_cast<Element const&>(node);
            if (candidate.is_html("input") && input_type(candidate) == "radio") {
                Attr const* const other = candidate.find_attribute("name");
                if (other && other->value == name->value && form_owner(candidate) == owner)
                    each(candidate);
            }
        }
        for (Node const* const child : node.children())
            self(self, *child);
    };
    walk(walk, radio.root());
}

// §4.10.20: a submittable element that is not disabled, read-only or
// otherwise barred; a form-associated custom element is one, its validity
// what its ElementInternals said.
bool validation_candidate(Element const& element);

// A text control's selection (HTML §4.10.18.6), in code points of its value.
// It is clamped to the value whenever the value changes (a clean textarea's
// text, a form reset, a type change), moved to the end when script sets
// another value, and set with the value by the user's edits.
struct TextSelection {
    enum class Direction { None, Forward, Backward };
    std::size_t start = 0;
    std::size_t end = 0;
    Direction direction = Direction::None;
    // The end the caret is at (what moves when the selection is extended),
    // and the other.
    std::size_t focus() const { return direction == Direction::Backward ? start : end; }
    std::size_t anchor() const { return direction == Direction::Backward ? end : start; }
    bool collapsed() const { return start == end; }
    bool same_range(TextSelection const& other) const
    {
        return start == other.start && end == other.end && direction == other.direction;
    }
    // The same selection held within a value of `length` code points.
    TextSelection clamped(std::size_t length) const;
};
// A file the reader chose for an <input type=file> (or dropped on one): what
// opens it, the name it goes by, and what the file system said of it when it
// was chosen (File API §4: a snapshot). `relative` is its path under the
// folder chosen, for webkitdirectory.
struct ChosenFile {
    std::shared_ptr<platform::FileAtHand const> file = {};
    std::string name;
    std::uint64_t size = 0;
    double modified = 0; // seconds since the epoch
    std::string type;
    std::string relative;
    // A file that is not on disk (a picture pasted from the clipboard): its
    // bytes, and nothing to open.
    std::shared_ptr<std::vector<std::uint8_t> const> bytes = {};
};

// When a file was last changed, in seconds since the epoch (the same value
// for the same file time all through a run), or -1 when it cannot be read.
double file_modified_seconds(std::string const& path);
// The file at `path`, which was this long and last changed then.
std::shared_ptr<platform::FileAtHand const> file_on_disk(std::string path, std::uint64_t size, double modified);

// Where the selection APIs apply (§4.10.5.4 table): selectionStart, End,
// Direction, setRangeText and setSelectionRange on text, search, url, tel
// and password inputs and on a textarea; select() on those and the other
// typed inputs too.
bool selection_applies(Element const& element);
bool select_applies(Element const& element);
// The same for an input of a type attribute's lowercased keyword.
bool select_applies_to_type(std::string const& keyword);
bool selection_applies_to_type(std::string const& keyword);
// How an input's value is kept (§4.10.5.4): as a value of its own, in its
// value attribute, there too but "on" without one, or as a file's name.
enum class ValueMode { Value, Default, DefaultOn, Filename };
ValueMode value_mode(std::string const& type);
// The value sanitization algorithm of an input type (§4.10.5.1): newlines
// out of a text field's, a url or email trimmed, a number, date or time that
// is not a valid one emptied, a range held within its ends and on its steps,
// a color written as its well writes one. The element gives the attributes
// the rules read (min, max and step, multiple, alpha and colorspace).
std::string sanitize_value(Element const& element, std::string const& type, std::string value);
// The ends, step and base of a range's or number's values (§4.10.5.1.13);
// no step when any value will do.
struct NumberRange {
    double min = 0;
    double max = 100;
    std::optional<double> step;
    double base = 0;
};
NumberRange range_of(Element const& input);
// A range's value for a number: within its ends, on the nearest step.
double value_in_range(NumberRange const& range, double value);
// A meter's or progress bar's numbers as they are shown (§4.10.13, §4.10.14):
// each held within its ends. A progress bar without a value is under way
// but says not how far.
struct Gauge {
    double value = 0;
    double min = 0;
    double max = 1;
    double low = 0;
    double high = 1;
    double optimum = 0.5;
    bool determinate = true;
    double position() const { return max > min ? (value - min) / (max - min) : 0; }
    // How good the value is: in the optimum's region, next to it, or in the
    // region farthest from it.
    enum class Region { Optimum, Suboptimum, EvenLess };
    Region region() const;
};
Gauge meter_gauge(Element const& meter);
Gauge progress_gauge(Element const& progress);
// Whether a type's value is a date or a time, or both.
bool date_like(std::string const& type);
// The value a date-like input has for a number (what value_as_number
// reads); nothing for one outside the years an input takes.
std::optional<std::string> date_like_text(std::string const& type, double number);
// valueAsNumber of an input's value: a number, range, date, month, week,
// time or datetime-local as the number it means, else NaN.
double value_as_number(std::string const& type, std::string_view value);
// stepUp(n) and stepDown(n) of a number, range, date or time input
// (§4.10.5.4), `steps` negative for down: the value it has after, as the
// type writes one.
// NotApplicable for another type, NoStep for step="any" (both are the
// method's InvalidStateError); Unchanged when the algorithm ends without a
// new value. `value` is the control's value now.
struct Stepped {
    enum class Outcome { NotApplicable, NoStep, Unchanged, Moved };
    Outcome outcome = Outcome::NotApplicable;
    std::string value;
};
Stepped stepped_value(Element const& element, std::string_view value, double steps);
// A textarea's API value from its raw value: CR LF and CR become LF.
std::string normalize_newlines(std::string value);

// ValidityState's flags (§4.10.20.1), in the order the interface lists them.
struct Validity {
    bool value_missing = false;
    bool type_mismatch = false;
    bool pattern_mismatch = false;
    bool too_long = false;
    bool too_short = false;
    bool range_underflow = false;
    bool range_overflow = false;
    bool step_mismatch = false;
    bool bad_input = false;
    bool custom_error = false;
    bool valid() const
    {
        return !(value_missing || type_mismatch || pattern_mismatch || too_long || too_short || range_underflow || range_overflow
            || step_mismatch || bad_input || custom_error);
    }
    std::uint16_t bits() const;
    static Validity from_bits(std::uint16_t bits);
};

// The flags of a candidate; all clear for an element that is not one.
Validity validity_state(Element const& element);
// validationMessage: what the browsers say for the first flag set (Firefox's
// words, the user agent this engine names), the custom message for a custom
// error; empty when the element is valid or not a candidate.
std::string validation_message(Element const& element);
// Whether a form, fieldset or control matches :valid (true) or :invalid
// (false); nothing for an element neither matches.
std::optional<bool> validity(Element const& element);

}
