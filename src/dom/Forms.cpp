#include "dom/Forms.h"

#include "css/ColorInput.h"
#include "net/Idna.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace sashfold::dom::forms {

namespace {

std::string lowercased(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return out;
}

}

std::string attribute_lower(dom::Element const& element, std::string_view name)
{
    dom::Attr const* attribute = element.find_attribute(name);
    return attribute ? lowercased(attribute->value) : std::string();
}

// An <input>'s type keyword: "text" when it is missing or unknown.
std::string input_type(dom::Element const& element)
{
    return input_type_of(attribute_lower(element, "type"));
}

std::string input_type_of(std::string_view attribute)
{
    static constexpr std::string_view known[] = { "hidden", "text", "search", "tel", "url", "email", "password",
        "date", "month", "week", "time", "datetime-local", "number", "range", "color", "checkbox", "radio", "file",
        "submit", "image", "reset", "button" };
    std::string type = lowercased(attribute);
    for (std::string_view const keyword : known) {
        if (type == keyword)
            return type;
    }
    return "text";
}

// The types whose field takes text, and so readonly (§4.10.5.3.3).
bool takes_readonly(std::string const& type)
{
    return type == "text" || type == "search" || type == "url" || type == "tel" || type == "email" || type == "password"
        || type == "date" || type == "month" || type == "week" || type == "time" || type == "datetime-local" || type == "number";
}

double file_modified_seconds(std::string const& path)
{
    std::error_code error;
    auto const stamp = std::filesystem::last_write_time(path, error);
    if (error)
        return -1;
    // The file clock's epoch is not the system clock's everywhere (and not
    // every library has clock_cast): the two are set side by side once, to
    // the second, so the same file time is the same number all through a run.
    static auto const offset = [] {
        auto const system_now = std::chrono::system_clock::now().time_since_epoch();
        auto const file_now = std::filesystem::file_time_type::clock::now().time_since_epoch();
        return std::chrono::duration_cast<std::chrono::seconds>(system_now) - std::chrono::duration_cast<std::chrono::seconds>(file_now);
    }();
    auto const seconds = std::chrono::duration_cast<std::chrono::seconds>(stamp.time_since_epoch()) + offset;
    return static_cast<double>(seconds.count());
}

namespace {
class FileOnDisk final : public platform::FileAtHand {
public:
    FileOnDisk(std::string path, std::uint64_t size, double modified)
        : m_path(std::move(path))
        , m_size(size)
        , m_modified(modified)
    {
    }
    Opening open(As as) const override
    {
        // (Opened first: what is then looked at is at least as new.)
        std::shared_ptr<platform::HeldFile> file = platform::HeldFile::open(m_path);
        double const modified = file_modified_seconds(m_path);
        if (!file || (as == As::ItWas && (file->size() != m_size || modified != m_modified)))
            return { nullptr, modified < 0 };
        return { std::move(file), false };
    }
    std::string path() const override { return m_path; }

private:
    std::string const m_path;
    std::uint64_t const m_size;
    double const m_modified;
};
}

std::shared_ptr<platform::FileAtHand const> file_on_disk(std::string path, std::uint64_t size, double modified)
{
    return std::make_shared<FileOnDisk>(std::move(path), size, modified);
}

TextSelection TextSelection::clamped(std::size_t length) const
{
    TextSelection out = *this;
    out.start = std::min(start, length);
    out.end = std::min(std::max(end, out.start), length);
    return out;
}

bool selection_applies(Element const& element)
{
    if (element.is_html("textarea"))
        return true;
    if (!element.is_html("input"))
        return false;
    std::string const type = input_type(element);
    return type == "text" || type == "search" || type == "url" || type == "tel" || type == "password";
}

std::string_view known_type(std::string const& keyword)
{
    static constexpr std::string_view known[] = { "hidden", "text", "search", "tel", "url", "email", "password", "date", "month", "week",
        "time", "datetime-local", "number", "range", "color", "checkbox", "radio", "file", "submit", "image", "reset", "button" };
    std::string_view type = keyword;
    if (std::find(std::begin(known), std::end(known), type) == std::end(known))
        type = "text";
    return type;
}

bool selection_applies_to_type(std::string const& keyword)
{
    std::string_view const type = known_type(keyword);
    return type == "text" || type == "search" || type == "url" || type == "tel" || type == "password";
}

bool select_applies_to_type(std::string const& keyword)
{
    std::string_view const type = known_type(keyword);
    return type == "text" || type == "search" || type == "url" || type == "tel" || type == "password" || type == "email" || type == "date"
        || type == "month" || type == "week" || type == "time" || type == "datetime-local" || type == "number" || type == "color"
        || type == "file";
}

bool select_applies(Element const& element)
{
    if (element.is_html("textarea"))
        return true;
    return element.is_html("input") && select_applies_to_type(input_type(element));
}

bool takes_placeholder(std::string const& type)
{
    return type == "text" || type == "search" || type == "url" || type == "tel" || type == "email" || type == "password"
        || type == "number";
}

bool takes_required(std::string const& type)
{
    return type != "hidden" && type != "range" && type != "color" && type != "submit" && type != "image" && type != "reset"
        && type != "button";
}

dom::Element const* element_parent(dom::Element const& element)
{
    dom::Node const* parent = element.parent();
    return parent && parent->is_element() ? static_cast<dom::Element const*>(parent) : nullptr;
}

// A fieldset that is disabled disables what it holds, but what is in its
// first legend (§4.10.15).
bool disabled_by_fieldset(dom::Element const& element)
{
    dom::Node const* child = &element;
    for (dom::Element const* ancestor = element_parent(element); ancestor; child = ancestor, ancestor = element_parent(*ancestor)) {
        if (!ancestor->is_html("fieldset") || !ancestor->has_attribute("disabled"))
            continue;
        dom::Element const* first_legend = nullptr;
        for (dom::Node const* node : ancestor->children()) {
            if (node->is_element() && static_cast<dom::Element const*>(node)->is_html("legend")) {
                first_legend = static_cast<dom::Element const*>(node);
                break;
            }
        }
        if (child != first_legend)
            return true;
    }
    return false;
}

bool can_be_disabled(dom::Element const& element)
{
    return element.is_html("button") || element.is_html("input") || element.is_html("select") || element.is_html("textarea")
        || element.is_html("optgroup") || element.is_html("option") || element.is_html("fieldset")
        || element.document().form_associated_custom.contains(&element);
}

bool actually_disabled(dom::Element const& element)
{
    if (element.is_html("optgroup"))
        return element.has_attribute("disabled");
    if (element.is_html("option")) {
        dom::Element const* parent = element_parent(element);
        return element.has_attribute("disabled") || (parent && parent->is_html("optgroup") && parent->has_attribute("disabled"));
    }
    return element.has_attribute("disabled") || disabled_by_fieldset(element);
}

dom::Element const* select_of(dom::Element const& option)
{
    bool grouped = false;
    for (dom::Element const* at = element_parent(option); at; at = element_parent(*at)) {
        if (at->is_html("select"))
            return at;
        if (at->is_html("option") || at->is_html("hr") || at->is_html("datalist"))
            return nullptr;
        if (at->is_html("optgroup") && std::exchange(grouped, true))
            return nullptr;
    }
    return nullptr;
}

namespace {

void gather_options(dom::Node const& node, bool grouped, std::vector<dom::Element const*>& out)
{
    for (dom::Node const* child : node.children()) {
        if (!child->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*child);
        if (element.is_html("option")) {
            out.push_back(&element);
            continue;
        }
        if (element.is_html("select") || element.is_html("hr") || element.is_html("datalist"))
            continue;
        bool const group = element.is_html("optgroup");
        if (group && grouped)
            continue;
        gather_options(element, grouped || group, out);
    }
}

// An attribute in no namespace, which is what these elements read.
dom::Attr const* plain_attribute(dom::Element const& element, std::string_view name)
{
    for (dom::Attr const& attribute : element.attributes()) {
        if (attribute.namespace_uri.empty() && attribute.local_name == name)
            return &attribute;
    }
    return nullptr;
}

void gather_option_text(dom::Node const& node, std::string& out)
{
    for (dom::Node const* child : node.children()) {
        if (child->is_text()) {
            out += static_cast<dom::Text const*>(child)->data;
        } else if (child->is_element()) {
            auto const& element = static_cast<dom::Element const&>(*child);
            if (!element.is_html("script") && !element.is_svg("script"))
                gather_option_text(element, out);
        }
    }
}

}

std::vector<dom::Element const*> select_options(dom::Element const& select)
{
    std::vector<dom::Element const*> out;
    gather_options(select, false, out);
    return out;
}

static dom::Element const* element_with_id(dom::Node const& root, std::string_view id)
{
    for (dom::Node const* const child : root.children()) {
        if (child->is_element()) {
            auto const& candidate = static_cast<dom::Element const&>(*child);
            if (dom::Attr const* const own = candidate.find_attribute("id"); own && own->value == id)
                return &candidate;
        }
        if (dom::Element const* const found = element_with_id(*child, id))
            return found;
    }
    return nullptr;
}

std::string child_text(dom::Element const& element)
{
    std::string out;
    for (dom::Node const* const child : element.children()) {
        if (child->is_text())
            out += static_cast<dom::Text const*>(child)->data;
    }
    return out;
}

std::string normalized_newlines(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r') {
            out += text[i];
            continue;
        }
        out += '\n';
        if (i + 1 < text.size() && text[i + 1] == '\n')
            ++i;
    }
    return out;
}

dom::Element const* form_owner(dom::Element const& element)
{
    if (dom::Attr const* const named = element.find_attribute("form"); named && element.is_connected()) {
        if (named->value.empty())
            return nullptr;
        dom::Element const* const found = element_with_id(element.root(), named->value);
        return found && found->is_html("form") ? found : nullptr;
    }
    if (auto const& owners = element.document().parser_form_owners; !owners.empty()) {
        if (auto const given = owners.find(&element); given != owners.end())
            return given->second;
    }
    for (dom::Element const* ancestor = element_parent(element); ancestor; ancestor = element_parent(*ancestor)) {
        if (ancestor->is_html("form"))
            return ancestor;
    }
    return nullptr;
}

std::string option_text(dom::Element const& option)
{
    std::string raw;
    gather_option_text(option, raw);
    std::string out;
    bool space = false;
    for (char const c : raw) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r') {
            space = !out.empty();
            continue;
        }
        if (std::exchange(space, false))
            out += ' ';
        out += c;
    }
    return out;
}

std::string option_value(dom::Element const& option)
{
    dom::Attr const* const value = plain_attribute(option, "value");
    return value ? value->value : option_text(option);
}

std::string option_label(dom::Element const& option)
{
    dom::Attr const* const label = plain_attribute(option, "label");
    return label && !label->value.empty() ? label->value : option_text(option);
}

int select_display_size(dom::Element const& select)
{
    if (dom::Attr const* const size = select.find_attribute("size")) {
        if (std::optional<double> const rows = leading_number(size->value); rows && *rows >= 1)
            return static_cast<int>(std::min(*rows, 10000.0));
    }
    return select.has_attribute("multiple") ? 4 : 1;
}

bool is_switch(Element const& element)
{
    return element.is_html("input") && element.has_attribute("switch") && input_type(element) == "checkbox";
}

bool is_list_box(dom::Element const& select)
{
    return select.has_attribute("multiple") || select_display_size(select) > 1;
}

std::vector<dom::Element const*> selected_options(dom::Element const& select, LiveChoice const& live)
{
    std::vector<dom::Element const*> const options = select_options(select);
    std::vector<dom::Element const*> out;
    bool const multiple = select.has_attribute("multiple");
    dom::Element const* chosen = nullptr;
    dom::Element const* marked = nullptr;
    bool all_deselected = true;
    for (dom::Element const* const option : options) {
        std::optional<bool> const said = live ? live(*option) : std::nullopt;
        all_deselected = all_deselected && said == false;
        if (multiple) {
            if (said.value_or(option->has_attribute("selected")))
                out.push_back(option);
        } else if (said == true) {
            chosen = option;
        } else if (!said && option->has_attribute("selected")) {
            marked = option;
        }
    }
    if (multiple)
        return out;
    // The last of several is the one: each took it from the one before.
    if (!chosen)
        chosen = marked;
    // A drop-down with nothing selected shows its first option, unless it
    // was left empty on purpose and no option has come since.
    if (!chosen && select_display_size(select) == 1 && !(all_deselected && live && live(select) == false)) {
        for (dom::Element const* const option : options) {
            if (!actually_disabled(*option)) {
                chosen = option;
                break;
            }
        }
    }
    if (chosen)
        out.push_back(chosen);
    return out;
}

std::vector<dom::Element const*> selected_options(dom::Element const& select)
{
    return selected_options(select, select.document().live_checked);
}

std::vector<std::pair<dom::Element const*, bool>> choose_options(dom::Element const& select, std::vector<dom::Element const*> const& chosen,
    LiveChoice const& live)
{
    std::vector<std::pair<dom::Element const*, bool>> states;
    for (dom::Element const* const option : select_options(select)) {
        bool const wanted = std::find(chosen.begin(), chosen.end(), option) != chosen.end();
        std::optional<bool> const said = live ? live(*option) : std::nullopt;
        // An option that is not selected anyway is left as it was, but for a
        // select that is to have none, which each of its options must say.
        if (wanted ? said != true : chosen.empty() ? said != false : said.value_or(option->has_attribute("selected")))
            states.emplace_back(option, wanted);
    }
    states.emplace_back(&select, !chosen.empty());
    return states;
}

// An option's selectedness; in no select, its own (§4.10.10).
bool option_selected(dom::Element const& option)
{
    dom::Element const* const select = select_of(option);
    if (!select) {
        std::optional<bool> const said = option.document().live_checked ? option.document().live_checked(option) : std::nullopt;
        return said.value_or(option.has_attribute("selected"));
    }
    std::vector<dom::Element const*> const selected = selected_options(*select);
    return std::find(selected.begin(), selected.end(), &option) != selected.end();
}

bool checkedness(dom::Element const& element)
{
    if (element.is_html("option"))
        return option_selected(element);
    if (!element.is_html("input"))
        return false;
    std::string const type = input_type(element);
    if (type != "checkbox" && type != "radio")
        return false;
    if (element.document().live_checked) {
        if (std::optional<bool> const live = element.document().live_checked(element))
            return *live;
    }
    return element.has_attribute("checked");
}

std::string control_value(dom::Element const& element)
{
    if (element.document().live_value) {
        if (std::optional<std::string> live = element.document().live_value(element))
            return *live;
    }
    if (element.is_html("textarea")) {
        std::string text;
        for (dom::Node const* child : element.children()) {
            if (child->is_text())
                text += static_cast<dom::Text const*>(child)->data;
        }
        return text;
    }
    if (element.is_html("select")) {
        std::vector<dom::Element const*> const selected = selected_options(element);
        return selected.empty() ? std::string() : option_value(*selected.front());
    }
    dom::Attr const* attribute = element.find_attribute("value");
    return attribute ? attribute->value : std::string();
}

// The radios of one group: the same name, the same form (§4.10.5.1.18).
bool editing_host_editable(dom::Element const& element)
{
    for (dom::Element const* ancestor = &element; ancestor; ancestor = element_parent(*ancestor)) {
        dom::Attr const* attribute = ancestor->find_attribute("contenteditable");
        if (!attribute)
            continue;
        std::string const value = lowercased(attribute->value);
        if (value.empty() || value == "true" || value == "plaintext-only")
            return true;
        if (value == "false")
            return false;
    }
    return false;
}

bool read_write(dom::Element const& element)
{
    if (element.is_html("input"))
        return takes_readonly(input_type(element)) && !element.has_attribute("readonly") && !actually_disabled(element);
    if (element.is_html("textarea"))
        return !element.has_attribute("readonly") && !actually_disabled(element);
    return editing_host_editable(element);
}

// A valid floating-point number (§2.3.4.3): an optional minus, digits with
// an optional fraction (or a fraction alone), an optional exponent; no
// white space, no plus, no infinity. Its value must be finite.
bool parse_number(std::string_view text, double& out)
{
    std::size_t i = 0;
    if (i < text.size() && text[i] == '-')
        ++i;
    std::size_t digits_seen = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
        ++i;
        ++digits_seen;
    }
    if (i < text.size() && text[i] == '.') {
        ++i;
        std::size_t fraction = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            ++i;
            ++fraction;
        }
        if (fraction == 0)
            return false;
        digits_seen += fraction;
    }
    if (digits_seen == 0)
        return false;
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < text.size() && (text[i] == '+' || text[i] == '-'))
            ++i;
        std::size_t exponent = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            ++i;
            ++exponent;
        }
        if (exponent == 0)
            return false;
    }
    if (i != text.size())
        return false;
    std::string const copy(text);
    out = std::strtod(copy.c_str(), nullptr);
    return std::isfinite(out);
}

std::optional<double> leading_number(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\f' || text[i] == '\r'))
        ++i;
    auto const digit = [&](std::size_t at) { return at < text.size() && text[at] >= '0' && text[at] <= '9'; };
    std::string number;
    if (i < text.size() && (text[i] == '-' || text[i] == '+')) {
        if (text[i] == '-')
            number += '-';
        ++i;
    }
    if (!digit(i) && !(i < text.size() && text[i] == '.' && digit(i + 1)))
        return std::nullopt;
    while (digit(i))
        number += text[i++];
    if (i < text.size() && text[i] == '.' && digit(i + 1)) {
        number += text[i++];
        while (digit(i))
            number += text[i++];
    }
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        std::size_t const sign = i + 1 < text.size() && (text[i + 1] == '+' || text[i + 1] == '-') ? 1 : 0;
        if (digit(i + 1 + sign)) {
            number += text.substr(i, 1 + sign);
            i += 1 + sign;
            while (digit(i))
                number += text[i++];
        }
    }
    double const value = std::strtod(number.c_str(), nullptr);
    return std::isfinite(value) ? std::optional<double>(value == 0 ? 0 : value) : std::nullopt;
}

std::optional<double> number_attribute(dom::Element const& element, std::string_view name)
{
    dom::Attr const* const attribute = element.find_attribute(name);
    return attribute ? leading_number(attribute->value) : std::nullopt;
}

std::vector<std::string> suggested_values(dom::Element const& input)
{
    std::vector<std::string> out;
    dom::Attr const* const list = input.find_attribute("list");
    if (!list || list->value.empty())
        return out;
    dom::Element const* const found = element_with_id(input.root(), list->value);
    if (!found || !found->is_html("datalist"))
        return out;
    auto const walk = [&](auto const& self, dom::Node const& node) -> void {
        for (dom::Node const* const child : node.children()) {
            if (!child->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*child);
            if (element.is_html("option") && !element.has_attribute("disabled"))
                out.push_back(option_value(element));
            self(self, element);
        }
    };
    walk(walk, *found);
    return out;
}

std::vector<double> suggested_numbers(dom::Element const& input)
{
    std::vector<double> out;
    for (std::string const& value : suggested_values(input)) {
        double number = 0;
        if (parse_number(value, number))
            out.push_back(number);
    }
    return out;
}

std::string number_text(double value)
{
    if (value == 0 || !std::isfinite(value))
        return "0";
    // The fewest digits that read back as the number, d.ddde±x.
    char text[40];
    for (int digits = 0; digits <= 16; ++digits) {
        std::snprintf(text, sizeof text, "%.*e", digits, std::fabs(value));
        if (std::strtod(text, nullptr) == std::fabs(value))
            break;
    }
    std::string_view const written = text;
    std::size_t const at = written.find('e');
    int const point = std::atoi(text + at + 1) + 1; // digits before the point
    std::string digits;
    for (char const c : written.substr(0, at)) {
        if (c >= '0' && c <= '9')
            digits += c;
    }
    while (digits.size() > 1 && digits.back() == '0')
        digits.pop_back();
    int const count = static_cast<int>(digits.size());
    std::string out = value < 0 ? "-" : "";
    if (point > 21 || point < -5) {
        out += digits.substr(0, 1);
        if (count > 1)
            out += "." + digits.substr(1);
        out += (point > 0 ? "e+" : "e-") + std::to_string(std::abs(point - 1));
    } else if (point <= 0) {
        out += "0." + std::string(static_cast<std::size_t>(-point), '0') + digits;
    } else if (count <= point) {
        out += digits + std::string(static_cast<std::size_t>(point - count), '0');
    } else {
        out += digits.substr(0, static_cast<std::size_t>(point)) + "." + digits.substr(static_cast<std::size_t>(point));
    }
    return out;
}

// Whether a control falls outside its min and max (§4.10.5.3.7): number
// fields; a range field is held within them and never does.
std::optional<bool> out_of_range(dom::Element const& element)
{
    if (!element.is_html("input"))
        return std::nullopt;
    std::string const type = input_type(element);
    if (type != "number" && type != "range")
        return std::nullopt;
    dom::Attr const* min = element.find_attribute("min");
    dom::Attr const* max = element.find_attribute("max");
    if (!min && !max)
        return std::nullopt;
    if (type == "range")
        return false;
    double value = 0;
    if (!parse_number(control_value(element), value))
        return false;
    double limit = 0;
    if (min && parse_number(min->value, limit) && value < limit)
        return true;
    if (max && parse_number(max->value, limit) && value > limit)
        return true;
    return false;
}

// A control that takes part in constraint validation (§4.10.20.1): not
// disabled, not read-only, not a button that is no submit button.
bool validation_candidate(dom::Element const& element)
{
    if (element.is_html("input")) {
        std::string const type = input_type(element);
        if (type == "hidden" || type == "reset" || type == "button")
            return false;
        // (readonly bars one of any type, the types it does nothing for too.)
        if (element.has_attribute("readonly"))
            return false;
        return !actually_disabled(element);
    }
    if (element.is_html("textarea"))
        return !element.has_attribute("readonly") && !actually_disabled(element);
    if (element.is_html("select"))
        return !actually_disabled(element);
    if (element.is_html("button"))
        return attribute_lower(element, "type") != "button" && attribute_lower(element, "type") != "reset" && !actually_disabled(element);
    // A form-associated custom element, unless it is disabled or has a
    // readonly attribute (§4.10.20, the elements barred).
    if (element.document().form_associated_custom.contains(&element))
        return !element.has_attribute("readonly") && !actually_disabled(element);
    return false;
}

std::string email_in_ascii(std::string const& value)
{
    if (std::none_of(value.begin(), value.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; }))
        return value;
    std::string out;
    for (std::size_t from = 0;;) {
        std::size_t const comma = value.find(',', from);
        std::string const one = value.substr(from, comma == std::string::npos ? std::string::npos : comma - from);
        std::size_t const at = one.find('@');
        std::optional<std::string> const domain = at == std::string::npos ? std::nullopt : net::domain_to_ascii(std::string_view(one).substr(at + 1));
        out += domain ? one.substr(0, at + 1) + *domain : one;
        if (comma == std::string::npos)
            return out;
        out += ',';
        from = comma + 1;
    }
}

bool plausible_email(std::string const& value)
{
    // §4.10.5.1.5's valid e-mail address: a local part of the permitted
    // characters, an @, and labels of letters, digits and hyphens, none
    // longer than 63 and none starting or ending with a hyphen.
    std::size_t const at = value.find('@');
    if (at == std::string::npos || at == 0 || at + 1 >= value.size())
        return false;
    constexpr std::string_view local_extra = ".!#$%&'*+/=?^_`{|}~-";
    for (std::size_t i = 0; i < at; ++i) {
        char const c = value[i];
        bool const alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && local_extra.find(c) == std::string_view::npos)
            return false;
    }
    std::string_view domain = std::string_view(value).substr(at + 1);
    while (!domain.empty()) {
        std::size_t const dot = domain.find('.');
        std::string_view const label = domain.substr(0, dot);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-')
            return false;
        for (char const c : label) {
            bool const alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
            if (!alnum && c != '-')
                return false;
        }
        if (dot == std::string_view::npos)
            break;
        domain.remove_prefix(dot + 1);
        if (domain.empty())
            return false;
    }
    return true;
}

namespace {

std::string trimmed_spaces(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\r' || text.front() == '\f'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r' || text.back() == '\f'))
        text.remove_suffix(1);
    return std::string(text);
}

// An absolute URL as far as a url input asks (§4.10.5.1.4): a scheme — a
// letter, then letters, digits, +, - or . — and a colon.
bool plausible_url(std::string const& value)
{
    std::size_t const colon = value.find(':');
    if (colon == std::string::npos || colon == 0)
        return false;
    for (std::size_t i = 0; i < colon; ++i) {
        char const c = value[i];
        bool const letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (i == 0 ? !letter : !(letter || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.'))
            return false;
    }
    return value.find_first_of(" \t\n\r\f") == std::string::npos;
}

bool takes_pattern(std::string const& type)
{
    return type == "text" || type == "search" || type == "url" || type == "tel" || type == "email" || type == "password";
}

// --- The date and time microsyntaxes (§2.3.5) ---------------------------------

std::optional<int> digits(std::string_view text, std::size_t& at, std::size_t count, bool at_least = false)
{
    std::size_t const start = at;
    while (at < text.size() && text[at] >= '0' && text[at] <= '9' && (at_least || at - start < count))
        ++at;
    if (at - start < count || (!at_least && at - start != count))
        return std::nullopt;
    if (at - start > 9)
        return std::nullopt;
    int value = 0;
    for (std::size_t i = start; i < at; ++i)
        value = value * 10 + (text[i] - '0');
    return value;
}

bool leap(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

int days_in_month(int year, int month)
{
    static constexpr int days[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return month == 2 && leap(year) ? 29 : days[month - 1];
}

// Days from 1970-01-01 to the date (proleptic Gregorian).
double days_from_civil(int year, int month, int day)
{
    int const y = month <= 2 ? year - 1 : year;
    int const era = (y >= 0 ? y : y - 399) / 400;
    int const yoe = y - era * 400;
    int const doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    int const doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<double>(era) * 146097.0 + static_cast<double>(doe) - 719468.0;
}

// A year (four digits or more, above zero) and a month.
bool parse_year_month(std::string_view text, std::size_t& at, int& year, int& month)
{
    std::optional<int> const y = digits(text, at, 4, true);
    if (!y || *y <= 0 || at >= text.size() || text[at] != '-')
        return false;
    ++at;
    std::optional<int> const m = digits(text, at, 2);
    if (!m || *m < 1 || *m > 12)
        return false;
    year = *y;
    month = *m;
    return true;
}

std::optional<double> parse_date_at(std::string_view text, std::size_t& at)
{
    int year = 0;
    int month = 0;
    if (!parse_year_month(text, at, year, month) || at >= text.size() || text[at] != '-')
        return std::nullopt;
    ++at;
    std::optional<int> const day = digits(text, at, 2);
    if (!day || *day < 1 || *day > days_in_month(year, month))
        return std::nullopt;
    return days_from_civil(year, month, *day);
}

// Milliseconds since midnight: HH:MM, then :SS and a fraction if given.
std::optional<double> parse_time_at(std::string_view text, std::size_t& at)
{
    std::optional<int> const hour = digits(text, at, 2);
    if (!hour || *hour > 23 || at >= text.size() || text[at] != ':')
        return std::nullopt;
    ++at;
    std::optional<int> const minute = digits(text, at, 2);
    if (!minute || *minute > 59)
        return std::nullopt;
    double ms = (static_cast<double>(*hour) * 60 + *minute) * 60000;
    if (at < text.size() && text[at] == ':') {
        ++at;
        std::optional<int> const second = digits(text, at, 2);
        if (!second || *second > 59)
            return std::nullopt;
        ms += *second * 1000.0;
        if (at < text.size() && text[at] == '.') {
            ++at;
            std::size_t const start = at;
            while (at < text.size() && text[at] >= '0' && text[at] <= '9')
                ++at;
            if (at == start || at - start > 3)
                return std::nullopt;
            double fraction = 0;
            double scale = 100;
            for (std::size_t i = start; i < at; ++i, scale /= 10)
                fraction += (text[i] - '0') * scale;
            ms += fraction;
        }
    }
    return ms;
}

// What a date-like input's value means as a number (§4.10.5.1.7–.11): days
// for a date, months for a month, milliseconds for a week, a time and a
// date-time; nothing for a string that is not a valid one of its kind.
std::optional<double> date_like_number(std::string const& type, std::string_view text)
{
    std::size_t at = 0;
    std::optional<double> result;
    if (type == "date") {
        if (std::optional<double> const days = parse_date_at(text, at))
            result = *days * 86400000.0;
    } else if (type == "month") {
        int year = 0;
        int month = 0;
        if (parse_year_month(text, at, year, month))
            result = (static_cast<double>(year) - 1970) * 12 + (month - 1);
    } else if (type == "week") {
        std::optional<int> const year = digits(text, at, 4, true);
        if (year && *year > 0 && at + 1 < text.size() && text[at] == '-' && text[at + 1] == 'W') {
            at += 2;
            std::optional<int> const week = digits(text, at, 2);
            // A year has 53 weeks when it starts on a Thursday, or on a
            // Wednesday in a leap year (ISO 8601).
            double const jan1 = days_from_civil(*year, 1, 1);
            int const weekday = static_cast<int>(std::fmod(std::fmod(jan1 + 3, 7) + 7, 7)); // 0 = Monday
            int const weeks = weekday == 3 || (weekday == 2 && leap(*year)) ? 53 : 52;
            if (week && *week >= 1 && *week <= weeks) {
                // The Monday of week 1: the week holding January 4th.
                double const jan4 = days_from_civil(*year, 1, 4);
                int const jan4_weekday = static_cast<int>(std::fmod(std::fmod(jan4 + 3, 7) + 7, 7));
                result = (jan4 - jan4_weekday + (*week - 1) * 7) * 86400000.0;
            }
        }
    } else if (type == "time") {
        result = parse_time_at(text, at);
    } else if (type == "datetime-local") {
        if (std::optional<double> const days = parse_date_at(text, at); days && at < text.size() && (text[at] == 'T' || text[at] == ' ')) {
            ++at;
            if (std::optional<double> const ms = parse_time_at(text, at))
                result = *days * 86400000.0 + *ms;
        }
    }
    if (!result || at != text.size())
        return std::nullopt;
    return result;
}

}

bool date_like(std::string const& type)
{
    return type == "date" || type == "month" || type == "week" || type == "time" || type == "datetime-local";
}

namespace {

// The step scale factor and default step and base of each type (§4.10.5.4).
struct StepRules {
    double scale = 1;
    double default_step = 1;
    double default_base = 0;
};

StepRules step_rules(std::string const& type)
{
    if (type == "date")
        return { 86400000.0, 1, 0 };
    if (type == "month")
        return { 1, 1, 0 };
    if (type == "week")
        return { 604800000.0, 1, -259200000.0 };
    if (type == "time" || type == "datetime-local")
        return { 1000, 60, 0 };
    return { 1, 1, 0 };
}

// Whether `value` less `base` is a whole number of `step`s, all three written
// as decimals: exact, whatever their sizes. Nothing when the step has more
// digits than this counts by.
std::optional<bool> decimal_multiple(std::string_view value, std::string_view base, std::string_view step)
{
    struct Decimal {
        std::string digits;
        int exponent = 0; // of the last digit
        bool negative = false;
    };
    auto const read = [](std::string_view text) {
        Decimal out;
        std::size_t i = 0;
        if (i < text.size() && (text[i] == '-' || text[i] == '+'))
            out.negative = text[i++] == '-';
        bool after_point = false;
        for (; i < text.size() && text[i] != 'e' && text[i] != 'E'; ++i) {
            if (text[i] == '.') {
                after_point = true;
                continue;
            }
            out.digits += text[i];
            out.exponent -= after_point ? 1 : 0;
        }
        if (i < text.size())
            out.exponent += std::atoi(std::string(text.substr(i + 1)).c_str());
        return out;
    };
    Decimal const parts[3] = { read(value), read(base), read(step) };
    int const least = std::min({ parts[0].exponent, parts[1].exponent, parts[2].exponent });
    auto const zeros = [least](Decimal const& of) { return of.exponent - least; };
    // (Ten times what is left over must still fit.)
    constexpr std::uint64_t most = 1'000'000'000'000'000'000;
    std::uint64_t unit = 0;
    auto const longer = [&unit](std::uint64_t digit) {
        unit = unit * 10 + digit;
        return unit <= most;
    };
    for (char const c : parts[2].digits) {
        if (!longer(static_cast<std::uint64_t>(c - '0')))
            return std::nullopt;
    }
    for (int i = 0; i < zeros(parts[2]); ++i) {
        if (!longer(0))
            return std::nullopt;
    }
    if (unit == 0 || zeros(parts[0]) > 2000 || zeros(parts[1]) > 2000)
        return std::nullopt;
    auto const left_over = [&](Decimal const& of) {
        std::uint64_t left = 0;
        for (char const c : of.digits)
            left = (left * 10 + static_cast<std::uint64_t>(c - '0')) % unit;
        for (int i = 0; i < zeros(of); ++i)
            left = left * 10 % unit;
        return of.negative && left != 0 ? unit - left : left;
    };
    return left_over(parts[0]) == left_over(parts[1]);
}

}

std::uint16_t Validity::bits() const
{
    bool const flags[10] = { value_missing, type_mismatch, pattern_mismatch, too_long, too_short, range_underflow, range_overflow,
        step_mismatch, bad_input, custom_error };
    std::uint16_t out = 0;
    for (int i = 0; i < 10; ++i)
        out = static_cast<std::uint16_t>(out | (flags[i] ? 1u << i : 0u));
    return out;
}

Validity Validity::from_bits(std::uint16_t bits)
{
    Validity v;
    bool* const flags[10] = { &v.value_missing, &v.type_mismatch, &v.pattern_mismatch, &v.too_long, &v.too_short, &v.range_underflow,
        &v.range_overflow, &v.step_mismatch, &v.bad_input, &v.custom_error };
    for (int i = 0; i < 10; ++i)
        *flags[i] = (bits & (1u << i)) != 0;
    return v;
}

namespace {

// Whether an element has constraints to report at all (the submittable
// elements, and a custom element that set its validity): a disabled one
// still reports its flags, it is only not a candidate (§4.10.20).
bool has_constraints(dom::Element const& element)
{
    return element.is_html("input") || element.is_html("select") || element.is_html("textarea") || element.is_html("button")
        || element.is_html("fieldset") || element.is_html("output") || element.is_html("object")
        || element.document().form_associated_custom.contains(&element);
}

}

namespace {

// A length attribute held against a value the reader typed.
std::optional<std::size_t> length_limit(dom::Element const& element, std::string_view name)
{
    dom::Attr const* const attribute = element.find_attribute(name);
    if (!attribute)
        return std::nullopt;
    double const limit = leading_number(attribute->value).value_or(-1);
    return limit >= 0 && limit < 1e9 ? std::optional(static_cast<std::size_t>(limit)) : std::nullopt;
}

std::size_t utf16_length(std::string_view text)
{
    std::size_t length = 0;
    for (char const c : text) {
        auto const byte = static_cast<unsigned char>(c);
        length += (byte & 0xC0) == 0x80 ? 0u : byte >= 0xF0 ? 2u : 1u;
    }
    return length;
}

void check_length(Validity& v, dom::Element const& element, std::string_view value)
{
    if (element.reader_input() != dom::Element::ReaderInput::Typed || value.empty())
        return;
    std::size_t const length = utf16_length(value);
    std::optional<std::size_t> const least = length_limit(element, "minlength");
    std::optional<std::size_t> const most = length_limit(element, "maxlength");
    v.too_short = least && length < *least;
    v.too_long = most && length > *most;
}

std::string characters(std::size_t count) { return std::to_string(count) + (count == 1 ? " character" : " characters"); }

}

Validity validity_state(dom::Element const& element)
{
    Validity v;
    if (!has_constraints(element))
        return v;
    dom::Document const& document = element.document();
    if (auto const it = document.internals_validity.find(&element); it != document.internals_validity.end())
        return Validity::from_bits(it->second.flags);
    if (auto const it = document.custom_validity.find(&element); it != document.custom_validity.end() && !it->second.empty())
        v.custom_error = true;
    bool const required = element.has_attribute("required");
    if (element.is_html("input")) {
        std::string const type = input_type(element);
        if (type == "checkbox") {
            v.value_missing = required && !checkedness(element);
            return v;
        }
        if (type == "radio") {
            bool group_required = false;
            bool group_checked = false;
            each_in_radio_group(element, [&](dom::Element const& radio) {
                group_required = group_required || radio.has_attribute("required");
                group_checked = group_checked || checkedness(radio);
            });
            // (One of no name is in no group, and nothing can be missing from it.)
            dom::Attr const* const name = element.find_attribute("name");
            v.value_missing = group_required && !group_checked && name != nullptr && !name->value.empty();
            return v;
        }
        std::string value = control_value(element);
        // email and url values are sanitized: their surrounding white space
        // goes (and an email list's, around each address, below).
        if (type == "email" || type == "url")
            value = trimmed_spaces(value);
        // required applies to a mutable control alone: one disabled or
        // read-only is not missing its value (§4.10.5.3.4).
        bool const mutable_control = !takes_readonly(type) || (!actually_disabled(element) && !element.has_attribute("readonly"));
        // A date-like value that is not a valid one of its kind is no value
        // (the value sanitization algorithm).
        std::optional<double> date_value;
        if (date_like(type) && !value.empty()) {
            date_value = date_like_number(type, value);
            if (!date_value)
                value.clear();
        }
        // So is a number that is not a valid floating-point number (what a user
        // types is badInput; a value set is sanitized to nothing).
        if (type == "number" && !value.empty()) {
            double parsed = 0;
            if (!parse_number(value, parsed))
                value.clear();
        }
        if (required && mutable_control && takes_required(type) && value.empty())
            v.value_missing = true;
        if (value.empty()) {
            v.bad_input = element.reader_input() == dom::Element::ReaderInput::Unreadable;
            return v;
        }
        if (takes_pattern(type)) // the types minlength and maxlength are for as well
            check_length(v, element, value);
        bool const multiple = element.has_attribute("multiple");
        std::vector<std::string> values;
        if (type == "email" && multiple) {
            std::size_t start = 0;
            for (;;) {
                std::size_t const comma = value.find(',', start);
                values.push_back(trimmed_spaces(std::string_view(value).substr(start, comma == std::string::npos ? std::string::npos : comma - start)));
                if (comma == std::string::npos)
                    break;
                start = comma + 1;
            }
        } else {
            values.push_back(value);
        }
        if (type == "email") {
            for (std::string& one : values)
                one = email_in_ascii(one);
            for (std::string const& one : values)
                v.type_mismatch = v.type_mismatch || !plausible_email(one);
        }
        if (type == "url")
            v.type_mismatch = !plausible_url(value);
        if (takes_pattern(type) && document.pattern_matches) {
            if (dom::Attr const* const pattern = element.find_attribute("pattern"); pattern) {
                for (std::string const& one : values) {
                    std::optional<bool> const matched = document.pattern_matches(pattern->value, one);
                    v.pattern_mismatch = v.pattern_mismatch || (matched && !*matched);
                }
            }
        }
        std::optional<double> number;
        if (type == "number" || type == "range") {
            double parsed = 0;
            if (!parse_number(value, parsed))
                return v; // sanitized away above
            number = parsed;
        } else if (date_value) {
            number = date_value;
        }
        if (!number)
            return v;
        // min and max, each when it parses as its type does.
        auto const bound = [&](std::string_view name) -> std::optional<double> {
            dom::Attr const* const attribute = element.find_attribute(name);
            if (!attribute)
                return std::nullopt;
            if (date_value)
                return date_like_number(type, attribute->value);
            double parsed = 0;
            return parse_number(attribute->value, parsed) ? std::optional<double>(parsed) : std::nullopt;
        };
        std::optional<double> const min = bound("min");
        std::optional<double> const max = bound("max");
        if (type != "range") {
            if (type == "time" && min && max && *min > *max) {
                // A reversed range (§4.10.5.1.10): a time outside it is before
                // the start and after the end at once.
                bool const outside = *number > *max && *number < *min;
                v.range_underflow = outside;
                v.range_overflow = outside;
            } else {
                v.range_underflow = min && *number < *min;
                v.range_overflow = max && *number > *max;
            }
        }
        // The step (§4.10.5.4): the type's default when absent or invalid,
        // none for "any", counted from min, else the value attribute, else the
        // type's default base.
        StepRules const rules = step_rules(type);
        std::string const step_text = attribute_lower(element, "step");
        if (step_text != "any") {
            double step = rules.default_step;
            if (!step_text.empty()) {
                double written = 0;
                if (parse_number(step_text, written) && written > 0)
                    step = type == "month" ? std::max(1.0, std::round(written)) : written;
            }
            step *= rules.scale;
            double base = rules.default_base;
            if (min) {
                base = *min;
            } else if (dom::Attr const* const initial = element.find_attribute("value")) {
                if (date_value) {
                    if (std::optional<double> const parsed = date_like_number(type, initial->value))
                        base = *parsed;
                } else {
                    double parsed = 0;
                    if (parse_number(initial->value, parsed))
                        base = parsed;
                }
            }
            double const steps = (*number - base) / step;
            double const nearest = std::round(steps);
            v.step_mismatch = std::fabs(steps - nearest) * step > std::fabs(step) * 1e-12 * std::max(1.0, std::fabs(nearest));
            // (So many steps away that a double cannot tell: digit by digit.)
            if (!date_value && std::fabs(steps) > 1e11) {
                dom::Attr const* const from = min ? element.find_attribute("min") : element.find_attribute("value");
                double read = 0;
                std::string_view const base_text = from && parse_number(from->value, read) ? std::string_view(from->value) : "0";
                bool const own_step = parse_number(step_text, read) && read > 0;
                v.step_mismatch = !decimal_multiple(value, base_text, own_step ? std::string_view(step_text) : "1").value_or(!v.step_mismatch);
            }
        }
        return v;
    }
    if (element.is_html("textarea")) {
        std::string const value = control_value(element);
        v.value_missing = required && !actually_disabled(element) && !element.has_attribute("readonly") && value.empty();
        check_length(v, element, value);
    }
    if (element.is_html("select") && required) {
        // Something chosen besides the placeholder: the first option of a
        // drop-down, when it says nothing and is in no group.
        std::vector<dom::Element const*> const selected = selected_options(element);
        dom::Element const* placeholder = nullptr;
        if (!is_list_box(element)) {
            std::vector<dom::Element const*> const options = select_options(element);
            if (!options.empty() && option_value(*options.front()).empty() && options.front()->parent() == &element)
                placeholder = options.front();
        }
        v.value_missing = std::none_of(selected.begin(), selected.end(), [&](dom::Element const* option) { return option != placeholder; });
    }
    return v;
}

namespace {

// A date's year, month and day from its days since 1970 (the inverse of
// days_from_civil), by the same proleptic calendar.
struct Civil {
    std::int64_t year = 1970;
    int month = 1;
    int day = 1;
};

Civil civil_from_days(double days)
{
    auto z = static_cast<std::int64_t>(days) + 719468;
    std::int64_t const era = (z >= 0 ? z : z - 146096) / 146097;
    std::int64_t const doe = z - era * 146097;
    std::int64_t const yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t const doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    std::int64_t const mp = (5 * doy + 2) / 153;
    Civil out;
    out.day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    out.month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    out.year = yoe + era * 400 + (out.month <= 2 ? 1 : 0);
    return out;
}

std::string padded(std::int64_t number, int width)
{
    std::string out = std::to_string(number);
    if (out.size() < static_cast<std::size_t>(width))
        out.insert(0, static_cast<std::size_t>(width) - out.size(), '0');
    return out;
}

// A time of day, its seconds and thousandths left out when they are nought.
std::string time_text(double ms)
{
    auto const whole = static_cast<std::int64_t>(ms);
    std::string out = padded(whole / 3600000, 2) + ":" + padded(whole / 60000 % 60, 2);
    if (std::int64_t const rest = whole % 60000; rest != 0) {
        out += ":" + padded(rest / 1000, 2);
        if (rest % 1000 != 0) {
            out += "." + padded(rest % 1000, 3);
            while (out.back() == '0')
                out.pop_back();
        }
    }
    return out;
}

}

std::optional<std::string> date_like_text(std::string const& type, double number)
{
    if (!std::isfinite(number))
        return std::nullopt;
    if (type == "time") {
        double const day = std::fmod(std::fmod(std::floor(number), 86400000.0) + 86400000.0, 86400000.0);
        return time_text(day);
    }
    if (type == "month") {
        double const months = std::floor(number);
        double const year = 1970 + std::floor(months / 12);
        if (year < 1 || year > 275760 || (year == 275760 && months - std::floor(months / 12) * 12 > 8))
            return std::nullopt;
        return padded(static_cast<std::int64_t>(year), 4) + "-" + padded(static_cast<std::int64_t>(months - std::floor(months / 12) * 12) + 1, 2);
    }
    // The first moment of year 1, and the last a script's Date can hold.
    if (number < -62135596800000.0 || number > 8640000000000000.0)
        return std::nullopt;
    double const days = std::floor(number / 86400000.0);
    if (type == "week") {
        // The week is its Thursday's year's (ISO 8601).
        double const monday = days - std::fmod(std::fmod(days + 3, 7) + 7, 7);
        std::int64_t const year = civil_from_days(monday + 3).year;
        double const first = days_from_civil(static_cast<int>(year), 1, 1);
        std::int64_t const week = static_cast<std::int64_t>((monday + 3 - first) / 7) + 1;
        if (year < 1)
            return std::nullopt;
        return padded(year, 4) + "-W" + padded(week, 2);
    }
    Civil const date = civil_from_days(days);
    std::string const text = padded(date.year, 4) + "-" + padded(date.month, 2) + "-" + padded(date.day, 2);
    if (type == "date")
        return text;
    if (type == "datetime-local")
        return text + "T" + time_text(number - days * 86400000.0);
    return std::nullopt;
}

NumberRange range_of(dom::Element const& input)
{
    NumberRange range;
    std::optional<double> const min = number_attribute(input, "min");
    range.min = min.value_or(0);
    range.max = number_attribute(input, "max").value_or(100);
    if (attribute_lower(input, "step") != "any") {
        std::optional<double> const step = number_attribute(input, "step");
        range.step = step && *step > 0 ? *step : 1;
    }
    range.base = min ? *min : number_attribute(input, "value").value_or(0);
    return range;
}

double value_in_range(NumberRange const& range, double value)
{
    // The ends the wrong way round: the lower one is the only value.
    if (range.max < range.min)
        return range.min;
    value = std::clamp(value, range.min, range.max);
    if (!range.step)
        return value;
    double const step = *range.step;
    // The nearest step, the higher of two as near, that is within the ends.
    double steps = std::floor((value - range.base) / step + 0.5 + 1e-9);
    if (range.base + steps * step > range.max + step * 1e-9)
        steps = std::floor((range.max - range.base) / step + 1e-9);
    if (range.base + steps * step < range.min - step * 1e-9)
        steps = std::ceil((range.min - range.base) / step - 1e-9);
    double const aligned = range.base + steps * step;
    if (aligned > range.max + step * 1e-9)
        return value; // no step falls within them
    // The sums' dust (0.1 three times) goes, a billion times finer than the
    // step or than one, whichever is finer.
    double const scale = std::pow(10, std::clamp(9 - std::floor(std::log10(step)), 9.0, 15.0));
    return std::fabs(aligned) * scale < 9007199254740992.0 ? std::round(aligned * scale) / scale : aligned;
}

Gauge meter_gauge(dom::Element const& meter)
{
    Gauge gauge;
    gauge.min = number_attribute(meter, "min").value_or(0);
    gauge.max = std::max(gauge.min, number_attribute(meter, "max").value_or(1));
    gauge.value = std::clamp(number_attribute(meter, "value").value_or(0), gauge.min, gauge.max);
    gauge.low = std::clamp(number_attribute(meter, "low").value_or(gauge.min), gauge.min, gauge.max);
    gauge.high = std::clamp(number_attribute(meter, "high").value_or(gauge.max), gauge.low, gauge.max);
    gauge.optimum = std::clamp(number_attribute(meter, "optimum").value_or(gauge.min + (gauge.max - gauge.min) / 2), gauge.min, gauge.max);
    return gauge;
}

Gauge progress_gauge(dom::Element const& progress)
{
    Gauge gauge;
    if (std::optional<double> const max = number_attribute(progress, "max"); max && *max > 0)
        gauge.max = *max;
    gauge.high = gauge.max;
    gauge.determinate = progress.has_attribute("value");
    gauge.value = std::clamp(number_attribute(progress, "value").value_or(0), 0.0, gauge.max);
    return gauge;
}

Gauge::Region Gauge::region() const
{
    if (optimum < low)
        return value <= low ? Region::Optimum : value <= high ? Region::Suboptimum : Region::EvenLess;
    if (optimum > high)
        return value >= high ? Region::Optimum : value >= low ? Region::Suboptimum : Region::EvenLess;
    return value >= low && value <= high ? Region::Optimum : Region::Suboptimum;
}

Stepped stepped_value(Element const& element, std::string_view value, double count)
{
    Stepped result;
    if (!element.is_html("input"))
        return result;
    std::string const type = input_type(element);
    bool const dated = date_like(type);
    if (type != "number" && type != "range" && !dated)
        return result;
    std::string const step_text = attribute_lower(element, "step");
    if (step_text == "any") {
        result.outcome = Stepped::Outcome::NoStep;
        return result;
    }
    result.outcome = Stepped::Outcome::Unchanged;
    // Every number here is in the type's own terms: the milliseconds, days
    // or months value_as_number answers.
    StepRules const rules = step_rules(type);
    double step = rules.default_step * rules.scale;
    if (std::optional<double> const written = leading_number(step_text); written && *written > 0)
        step = *written * rules.scale;
    if (dated)
        step = std::max(1.0, std::round(step));
    auto const read = [&](std::string_view text) -> std::optional<double> {
        if (dated)
            return date_like_number(type, text);
        double parsed = 0;
        return parse_number(text, parsed) ? std::optional<double>(parsed) : std::nullopt;
    };
    auto const bound = [&](std::string_view name) -> std::optional<double> {
        dom::Attr const* const attribute = element.find_attribute(name);
        if (!attribute)
            return std::nullopt;
        return dated ? read(attribute->value) : leading_number(attribute->value);
    };
    std::optional<double> min = bound("min");
    std::optional<double> max = bound("max");
    double const base = min ? *min : bound("value").value_or(rules.default_base);
    // A range has both ends whatever its attributes say (§4.10.5.1.13).
    if (type == "range") {
        if (!min)
            min = 0;
        if (!max)
            max = std::max(100.0, *min);
    }
    // A time is one of a day's.
    if (type == "time") {
        min = min.value_or(0);
        max = max.value_or(86399999.0);
    }
    if (min && max && *min > *max)
        return result;
    // The step-aligned value nearest a number from below, or from above.
    auto const aligned_below = [&](double number) { return base + std::floor((number - base) / step + 1e-9) * step; };
    auto const aligned_above = [&](double number) { return base + std::ceil((number - base) / step - 1e-9) * step; };
    if (min && max && aligned_above(*min) > *max)
        return result;
    double number = read(value).value_or(0);
    double const before = number;
    double const steps_from_base = (number - base) / step;
    if (std::fabs(steps_from_base - std::round(steps_from_base)) * step > std::fabs(step) * 1e-9 * std::max(1.0, std::fabs(steps_from_base)))
        number = count < 0 ? aligned_below(number) : aligned_above(number);
    else
        number += count * step;
    if (min && number < *min)
        number = aligned_above(*min);
    if (max && number > *max)
        number = aligned_below(*max);
    // (A field with nothing in it starts from nought, and takes the bound.)
    if (!value.empty() && ((count < 0 && number > before) || (count > 0 && number < before)))
        return result;
    std::string written;
    if (dated) {
        std::optional<std::string> text = date_like_text(type, number);
        if (!text)
            return result;
        written = std::move(*text);
    } else {
        // Written as the shortest decimal that reads back as it, the sums'
        // dust (0.1 three times) rounded away at the step's own precision.
        double const rounded = std::round(number / step) * step;
        if (std::fabs(rounded - number) <= std::fabs(step) * 1e-9)
            number = rounded;
        written = number_text(number);
    }
    if (written == value)
        return result;
    result.outcome = Stepped::Outcome::Moved;
    result.value = std::move(written);
    return result;
}

ValueMode value_mode(std::string const& type)
{
    if (type == "hidden" || type == "submit" || type == "image" || type == "reset" || type == "button")
        return ValueMode::Default;
    if (type == "checkbox" || type == "radio")
        return ValueMode::DefaultOn;
    return type == "file" ? ValueMode::Filename : ValueMode::Value;
}

std::string validation_message(dom::Element const& element)
{
    Validity const v = validity_state(element);
    if (v.valid())
        return std::string();
    dom::Document const& document = element.document();
    if (auto const it = document.internals_validity.find(&element); it != document.internals_validity.end())
        return it->second.message;
    if (v.custom_error)
        return document.custom_validity.at(&element);
    std::string const type = element.is_html("input") ? input_type(element) : std::string();
    if (v.bad_input)
        return date_like(type) ? "Please enter a valid value. The field is incomplete or has an invalid date." : "Please enter a number.";
    if (v.value_missing) {
        if (type == "checkbox")
            return "Please check this box if you want to proceed.";
        if (type == "radio")
            return "Please select one of these options.";
        if (type == "file")
            return "Please select a file.";
        if (element.is_html("select"))
            return "Please select an item in the list.";
        return "Please fill out this field.";
    }
    if (v.type_mismatch)
        return type == "email" ? "Please enter an email address." : "Please enter a URL.";
    if (v.pattern_mismatch) {
        dom::Attr const* const title = element.find_attribute("title");
        return title && !title->value.empty() ? "Please match the requested format: " + title->value + "." : "Please match the requested format.";
    }
    if (v.too_short || v.too_long) {
        std::size_t const length = utf16_length(control_value(element));
        return (v.too_short ? "Please lengthen this text to " + characters(*length_limit(element, "minlength")) + " or more"
                            : "Please shorten this text to " + characters(*length_limit(element, "maxlength")) + " or less")
            + " (you are currently using " + characters(length) + ").";
    }
    if (v.range_underflow)
        return "Please select a value that is no less than " + element.find_attribute("min")->value + ".";
    if (v.range_overflow)
        return "Please select a value that is no more than " + element.find_attribute("max")->value + ".";
    if (v.step_mismatch)
        return "Please select a valid value.";
    return std::string();
}

namespace {

// A form or fieldset is invalid when a control in it is.
// Whether something under a node is not valid: any control, or a form's own.
bool holds_invalid(dom::Node const& under, dom::Element const* form)
{
    for (dom::Node const* child : under.children()) {
        if (!child->is_element())
            continue;
        auto const& control = static_cast<dom::Element const&>(*child);
        if ((!validity_state(control).valid() && (form == nullptr || form_owner(control) == form)) || holds_invalid(control, form))
            return true;
    }
    return false;
}

}

std::optional<bool> validity(dom::Element const& element)
{
    if (element.is_html("form"))
        return !holds_invalid(element.root(), &element);
    if (element.is_html("fieldset"))
        return !holds_invalid(element, nullptr);
    if (!validation_candidate(element))
        return std::nullopt;
    return validity_state(element).valid();
}

// The value sanitization algorithm of each input type (§4.10.5.1): what a
// value set by script, by the attribute or by a type change becomes.
std::string sanitize_value(dom::Element const& element, std::string const& type, std::string value)
{
    auto const strip_newlines = [](std::string& text) {
        std::erase_if(text, [](char c) { return c == '\n' || c == '\r'; });
    };
    auto const ascii_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; };
    auto const trim = [&](std::string& text) {
        std::size_t from = 0;
        while (from < text.size() && ascii_space(text[from]))
            ++from;
        std::size_t to = text.size();
        while (to > from && ascii_space(text[to - 1]))
            --to;
        text = text.substr(from, to - from);
    };
    if (type == "text" || type == "search" || type == "tel" || type == "password") {
        strip_newlines(value);
    } else if (type == "url") {
        strip_newlines(value);
        trim(value);
    } else if (type == "email") {
        strip_newlines(value);
        if (element.has_attribute("multiple")) {
            std::string joined;
            for (std::size_t from = 0;;) {
                std::size_t const comma = value.find(',', from);
                std::string one = value.substr(from, comma == std::string::npos ? std::string::npos : comma - from);
                trim(one);
                joined += one;
                if (comma == std::string::npos)
                    break;
                joined += ',';
                from = comma + 1;
            }
            value = std::move(joined);
        } else {
            trim(value);
        }
    } else if (type == "number") {
        double parsed = 0;
        if (!parse_number(value, parsed))
            value.clear();
    } else if (type == "range") {
        // Not a number: the middle. Out of its ends or off its steps: the
        // nearest value that is neither.
        NumberRange const range = range_of(element);
        double parsed = 0;
        bool const valid = parse_number(value, parsed);
        double const wanted = valid ? parsed : range.max < range.min ? range.min : range.min + (range.max - range.min) / 2;
        double const held = value_in_range(range, wanted);
        if (!valid || held != parsed)
            value = number_text(held);
    } else if (type == "color") {
        value = css::color_well_value(value, element.has_attribute("alpha"), attribute_lower(element, "colorspace") == "display-p3");
    } else if (type == "datetime-local") {
        // The date and the time, as the shortest such string.
        std::optional<double> const number = date_like_number(type, value);
        value = number ? date_like_text(type, *number).value_or(std::string()) : std::string();
    } else if (date_like(type)) {
        if (!date_like_number(type, value))
            value.clear();
    }
    return value;
}

// valueAsNumber (§4.10.5.4): what a number, range or date-like value means
// as a number; NaN for any other type, and for a value that is no valid one.
double value_as_number(std::string const& type, std::string_view value)
{
    if (type == "number" || type == "range") {
        double parsed = 0;
        return parse_number(value, parsed) ? parsed : std::nan("");
    }
    if (date_like(type)) {
        if (std::optional<double> const number = date_like_number(type, value))
            return *number;
    }
    return std::nan("");
}

// A textarea's API value: its raw value with every CR LF pair and lone CR
// made a LF (§4.10.11).
std::string normalize_newlines(std::string value)
{
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\r') {
            out += '\n';
            if (i + 1 < value.size() && value[i + 1] == '\n')
                ++i;
        } else {
            out += value[i];
        }
    }
    return out;
}

}
