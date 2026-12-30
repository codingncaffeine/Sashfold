#include "layout/Controls.h"

#include <algorithm>
#include <cmath>

#include "core/Ascii.h"
#include "css/ComputedStyle.h"
#include "dom/Dom.h"

namespace sashfold::layout {

namespace {

std::string attribute_or(dom::Element const& element, std::string_view name, std::string fallback)
{
    dom::Attr const* attribute = element.find_attribute(name);
    return attribute ? attribute->value : std::move(fallback);
}

std::string lowercase(std::string text)
{
    for (char& c : text)
        c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    return text;
}

bool is_html_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

void gather_text(dom::Node const& node, std::string& out)
{
    for (dom::Node const* child : node.children()) {
        if (child->is_text())
            out += static_cast<dom::Text const*>(child)->data;
        else if (child->is_element())
            gather_text(*child, out);
    }
}

// The <option> children of a select or an optgroup, in order.
void collect_rows(dom::Node const& node, bool grouped, bool disabled, std::function<bool(dom::Element const&)> const& shown,
    std::vector<SelectRow>& rows)
{
    for (dom::Node const* child : node.children()) {
        if (!child->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*child);
        if (element.has_attribute("hidden") || (shown && !shown(element)))
            continue;
        if (element.is_html("option")) {
            SelectRow row;
            row.label = dom::forms::option_label(element);
            row.option = &element;
            row.element = &element;
            row.disabled = disabled || element.has_attribute("disabled");
            row.grouped = grouped;
            rows.push_back(std::move(row));
        } else if (element.is_html("optgroup")) {
            if (grouped)
                continue;
            SelectRow row;
            row.label = attribute_or(element, "label", "");
            row.element = &element;
            row.disabled = element.has_attribute("disabled");
            bool const off = row.disabled;
            rows.push_back(std::move(row));
            collect_rows(element, true, off, shown, rows);
        } else if (element.is_html("hr")) {
            SelectRow row;
            row.line = true;
            rows.push_back(std::move(row));
        } else if (!element.is_html("select") && !element.is_html("datalist")) {
            collect_rows(element, grouped, disabled, shown, rows);
        }
    }
}

} // namespace

ControlKind control_kind(dom::Element const& element)
{
    if (element.is_html("textarea"))
        return ControlKind::TextArea;
    if (element.is_html("select"))
        return ControlKind::Select;
    if (element.is_html("progress"))
        return ControlKind::Progress;
    if (element.is_html("meter"))
        return ControlKind::Meter;
    std::string const type = lowercase(attribute_or(element, "type", ""));
    if (element.is_html("button"))
        return type == "button" || type == "reset" ? ControlKind::Button : ControlKind::Submit;
    if (type == "password")
        return ControlKind::Password;
    if (type == "checkbox")
        return ControlKind::Checkbox;
    if (type == "radio")
        return ControlKind::Radio;
    if (type == "submit" || type == "image")
        return ControlKind::Submit;
    if (type == "button" || type == "reset")
        return ControlKind::Button;
    if (type == "hidden")
        return ControlKind::Hidden;
    if (type == "file")
        return ControlKind::File;
    if (type == "range")
        return ControlKind::Range;
    if (type == "color")
        return ControlKind::Color;
    if (dom::forms::date_like(type))
        return ControlKind::Date;
    return ControlKind::Text;
}

bool is_control(dom::Element const& element)
{
    if (element.is_html("button") || element.is_html("select") || element.is_html("textarea"))
        return true;
    return element.is_html("input") && control_kind(element) != ControlKind::Hidden;
}

bool is_widget(dom::Element const& element)
{
    return is_control(element) || element.is_html("progress") || element.is_html("meter");
}

bool lays_out_contents(dom::Element const& element)
{
    return element.is_html("button");
}

bool drawn_natively(ControlKind kind, css::ComputedStyle const& style)
{
    bool const bar = kind == ControlKind::Progress || kind == ControlKind::Meter;
    return style.appearance != css::Appearance::None && !(bar && (style.author_border || style.author_background));
}

bool is_text_kind(ControlKind kind)
{
    return kind == ControlKind::Text || kind == ControlKind::Password
        || kind == ControlKind::TextArea;
}

ControlState const* ControlStates::find(dom::Element const& element) const
{
    auto const it = states.find(&element);
    return it == states.end() ? nullptr : &it->second;
}

std::string element_text(dom::Element const& element)
{
    std::string raw;
    gather_text(element, raw);
    std::string out;
    bool pending_space = false;
    for (char const c : raw) {
        if (is_html_space(c)) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space)
            out += ' ';
        pending_space = false;
        out += c;
    }
    return out;
}

dom::forms::LiveChoice live_choice(ControlStates const* states)
{
    return [states](dom::Element const& element) -> std::optional<bool> {
        ControlState const* const state = states ? states->find(element) : nullptr;
        return state ? state->checked : std::nullopt;
    };
}

std::vector<dom::Element const*> selected_options(dom::Element const& select, ControlStates const* states)
{
    return dom::forms::selected_options(select, live_choice(states));
}

std::vector<SelectRow> select_rows(dom::Element const& select, ControlStates const* states, std::function<bool(dom::Element const&)> const& shown)
{
    std::vector<SelectRow> rows;
    collect_rows(select, false, false, shown, rows);
    std::vector<dom::Element const*> const selected = selected_options(select, states);
    for (SelectRow& row : rows)
        row.selected = row.option && std::find(selected.begin(), selected.end(), row.option) != selected.end();
    return rows;
}

std::string control_value(dom::Element const& element, ControlStates const* states)
{
    ControlKind const kind = control_kind(element);
    // A page drawn with no window over it keeps no states: what a script
    // gave a field is its document's to say.
    if (!states && (is_text_kind(kind) || kind == ControlKind::Range || kind == ControlKind::Color) && element.document().live_value) {
        if (std::optional<std::string> live = element.document().live_value(element))
            return std::move(*live);
    }
    if (kind == ControlKind::Select) {
        std::vector<dom::Element const*> const selected = selected_options(element, states);
        return selected.empty() ? std::string() : dom::forms::option_value(*selected.front());
    }
    ControlState const* const state = states ? states->find(element) : nullptr;
    if (kind == ControlKind::Checkbox || kind == ControlKind::Radio)
        return attribute_or(element, "value", "on");
    if (kind == ControlKind::TextArea) {
        if (state && state->value)
            return *state->value;
        std::string text;
        gather_text(element, text);
        return text;
    }
    std::string value = state && state->value ? *state->value : attribute_or(element, "value", "");
    // What a range or a color well shows is always a value of its kind.
    if (kind == ControlKind::Range || kind == ControlKind::Color)
        return dom::forms::sanitize_value(element, dom::forms::input_type(element), std::move(value));
    return value;
}

bool control_checked(dom::Element const& element, ControlStates const* states)
{
    if (ControlState const* state = states ? states->find(element) : nullptr;
        state && state->checked)
        return *state->checked;
    if (!states && element.document().live_checked)
        return element.document().live_checked(element).value_or(element.has_attribute("checked"));
    return element.has_attribute("checked");
}

std::string control_caption(dom::Element const& element, ControlStates const* states)
{
    ControlKind const kind = control_kind(element);
    switch (kind) {
    case ControlKind::Submit:
    case ControlKind::Button: {
        // A <button> shows its children, laid out as any box's are.
        if (element.is_html("button"))
            return {};
        if (dom::Attr const* value = element.find_attribute("value"))
            return value->value;
        if (lowercase(attribute_or(element, "type", "")) == "reset")
            return "Reset";
        return kind == ControlKind::Submit ? "Submit" : "";
    }
    case ControlKind::Select: {
        if (dom::forms::is_list_box(element))
            return {};
        std::vector<dom::Element const*> const selected = selected_options(element, states);
        return selected.empty() ? std::string() : dom::forms::option_label(*selected.front());
    }
    case ControlKind::File:
        return "Choose File";
    case ControlKind::Checkbox:
    case ControlKind::Radio:
    case ControlKind::Hidden:
    case ControlKind::Range:
    case ControlKind::Color:
        return "";
    case ControlKind::Date: {
        std::string out;
        for (DatePiece const& piece : date_pieces(dom::forms::input_type(element), date_shows_seconds(element, states), date_edit(element, states).parts))
            out += piece.text;
        return out;
    }
    default:
        return control_value(element, states);
    }
}

bool date_shows_seconds(dom::Element const& element, ControlStates const* states)
{
    std::string const type = dom::forms::input_type(element);
    if (type != "time" && type != "datetime-local")
        return false;
    // A step that is no whole number of minutes stops at some seconds.
    std::optional<double> const step = dom::forms::number_attribute(element, "step");
    if (step && *step > 0 && std::fmod(*step, 60) != 0)
        return true;
    DateParts const parts = date_parts_of(type, dom::forms::sanitize_value(element, type, control_value(element, states)));
    return parts[DatePart::Second] > 0 || parts.milliseconds > 0;
}

DateEdit date_edit(dom::Element const& element, ControlStates const* states)
{
    std::string const type = dom::forms::input_type(element);
    std::string const value = dom::forms::sanitize_value(element, type, control_value(element, states));
    ControlState const* const state = states ? states->find(element) : nullptr;
    if (state && state->date && date_value_of(type, date_shows_seconds(element, states), state->date->parts) == value)
        return *state->date;
    DateEdit out;
    out.parts = date_parts_of(type, value);
    if (state && state->date)
        out.at = state->date->at;
    return out;
}

}
