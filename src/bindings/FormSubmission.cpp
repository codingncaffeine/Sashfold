// Submitting a form (HTML §4.10.21): the list of its entries, the ways that
// list is written into an address or a body, and the navigation it makes.

#include "bindings/Internal.h"
#include "bindings/NodeSupport.h"

#include <algorithm>
#include <tuple>

#include "core/Ascii.h"
#include "core/Bidi.h"
#include "core/Unicode.h"
#include "dom/Dom.h"
#include "dom/Forms.h"
#include "html/Encoding.h"
#include "html/Serializer.h"
#include "net/PostedForm.h"

namespace sashfold::bindings {

namespace {

// The "constructing entry list" flags of the forms whose lists are being
// made: a submission or a FormData asked for meanwhile gets none.
std::vector<dom::Element const*>& forms_in_construction()
{
    static thread_local std::vector<dom::Element const*> forms;
    return forms;
}

bool is_button(dom::Element const& element)
{
    std::string const type = dom::forms::attribute_lower(element, "type");
    return element.is_html("button")
        || (element.is_html("input") && (type == "submit" || type == "image" || type == "button" || type == "reset"));
}

bool in_datalist(dom::Element const& element)
{
    for (dom::Node const* up = element.parent(); up != nullptr; up = up->parent()) {
        if (up->is_element() && static_cast<dom::Element const*>(up)->is_html("datalist"))
            return true;
    }
    return false;
}

// What dirname sends for a control (§4.10.19.2, §3.2.6.4 "the
// directionality"): as the nearest dir says, auto read from the control's
// value or an ancestor's text.
std::string_view directionality(Realm::Internals& in, dom::Element const& control)
{
    for (dom::Node const* node = &control; node != nullptr; node = node->parent_or_host()) {
        if (!node->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*node);
        std::string const dir = dom::forms::attribute_lower(element, "dir");
        if (dir == "ltr" || dir == "rtl")
            return dir == "rtl" ? "rtl" : "ltr";
        if (dir == "auto") {
            std::string const text = &element == &control ? control_value_of(in, control) : html::text_content(element);
            return first_strong_is_rtl(decode_utf8(text, true)) ? "rtl" : "ltr";
        }
        if (&element == &control && dom::forms::input_type(element) == "tel" && element.is_html("input"))
            return "ltr";
    }
    return "ltr";
}

// Whether dirname applies to a control.
bool sends_direction(dom::Element const& control)
{
    if (control.is_html("textarea"))
        return true;
    if (!control.is_html("input"))
        return false;
    std::string const type = dom::forms::input_type(control);
    return type == "hidden" || type == "text" || type == "search" || type == "tel" || type == "url" || type == "email" || type == "password"
        || type == "submit" || type == "reset" || type == "button";
}

// A text area's value as wrap=hard sends it: a line break wherever its lines
// would pass `cols` letters, after the last space that fits.
std::string wrapped_hard(dom::Element const& area, std::string const& value)
{
    if (dom::forms::attribute_lower(area, "wrap") != "hard")
        return value;
    std::size_t cols = 20;
    if (dom::Attr const* const written = area.find_attribute("cols")) {
        std::size_t number = 0;
        for (char const c : written->value) {
            if (c < '0' || c > '9' || number > 100000)
                break;
            number = number * 10 + static_cast<std::size_t>(c - '0');
        }
        if (number > 0)
            cols = number;
    }
    std::u32string const text = decode_utf8(value, true);
    std::u32string out;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t const end = std::min(text.find(U'\n', start), text.size());
        while (end - start > cols) {
            std::size_t cut = start + cols;
            // (A space that ends a line stays on it.)
            std::size_t const space = text.rfind(U' ', cut);
            if (space != std::u32string::npos && space > start)
                cut = std::min(space + 1, end);
            if (cut >= end)
                break;
            out.append(text, start, cut - start);
            out += U'\n';
            start = cut;
        }
        out.append(text, start, end - start);
        if (end == text.size())
            break;
        out += U'\n';
        start = end + 1;
    }
    return to_utf8(out);
}

// The form's encoding (§4.10.21.5 "pick an encoding"): the first its
// accept-charset names that can be written, else the document's.
html::Encoding form_encoding(dom::Element const& form)
{
    if (dom::Attr const* const accepted = form.find_attribute("accept-charset")) {
        std::string label;
        for (char const c : accepted->value + " ") {
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f') {
                label += c;
                continue;
            }
            std::optional<html::Encoding> const named = label.empty() ? std::nullopt : html::encoding_from_label(label);
            label.clear();
            if (named)
                return *named == html::Encoding::Windows1252 ? html::Encoding::Windows1252 : html::Encoding::Utf8;
        }
    }
    return html::Encoding::Utf8;
}

// Every line break as CR LF.
std::string with_crlf(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\r' && text[i] != '\n') {
            out += text[i];
            continue;
        }
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
            ++i;
        out += "\r\n";
    }
    return out;
}

// application/x-www-form-urlencoded, a file by its name.
std::string urlencoded(std::vector<FormEntry> const& entries, html::Encoding encoding)
{
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    auto const add = [&](std::string const& text) {
        for (char const raw : html::encode_for_form(with_crlf(text), encoding)) {
            auto const c = static_cast<unsigned char>(raw);
            if (c == ' ') {
                out += '+';
            } else if (is_ascii_alphanumeric(c) || c == '*' || c == '-' || c == '.' || c == '_') {
                out += raw;
            } else {
                out += '%';
                out += hex[c >> 4];
                out += hex[c & 15];
            }
        }
    };
    for (FormEntry const& entry : entries) {
        if (!out.empty())
            out += '&';
        add(entry.name);
        out += '=';
        add(entry.file ? entry.filename : entry.value);
    }
    return out;
}

// text/plain (§4.10.21.8): name=value lines.
std::string plain_text(std::vector<FormEntry> const& entries, html::Encoding encoding)
{
    std::string out;
    for (FormEntry const& entry : entries)
        out += with_crlf(entry.name) + "=" + with_crlf(entry.file ? entry.filename : entry.value) + "\r\n";
    return html::encode_for_form(out, encoding);
}

// Where a dialog's result comes from: the submitter's value, or where an
// image button was clicked.
std::optional<std::string> dialog_result(Realm::Internals& in, dom::Element const* submitter)
{
    if (!submitter)
        return std::nullopt;
    if (submitter->is_html("input") && dom::forms::input_type(*submitter) == "image") {
        auto const clicked = in.image_clicks.find(submitter);
        std::pair<int, int> const at = clicked == in.image_clicks.end() ? std::pair<int, int> {} : clicked->second;
        return std::to_string(at.first) + "," + std::to_string(at.second);
    }
    dom::Attr const* const value = submitter->find_attribute("value");
    return value ? std::optional<std::string>(value->value) : std::nullopt;
}

} // namespace

// Text from the tree with each lone surrogate in it, which a script may have
// written there, made U+FFFD.
std::string scalar_values(std::string const& text)
{
    if (text.find('\xED') == std::string::npos)
        return text;
    std::u32string points = decode_utf8(text, true);
    for (char32_t& c : points) {
        if (is_surrogate(c))
            c = 0xFFFD;
    }
    return to_utf8(points);
}

bool construct_entry_list(Realm::Internals& in, dom::Element& form, dom::Element* submitter, js::Object& data, html::Encoding encoding)
{
    std::vector<dom::Element const*>& constructing = forms_in_construction();
    if (std::find(constructing.begin(), constructing.end(), &form) != constructing.end())
        return false;
    constructing.push_back(&form);
    struct Lowered {
        dom::Element const* form;
        ~Lowered() { std::erase(forms_in_construction(), form); }
    } const lowered { &form };

    std::vector<FormEntry>& entries = *entries_of_form_data(data);
    auto const add = [&entries](std::string const& name, std::string const& value) { entries.push_back({ scalar_values(name), scalar_values(value), nullptr, "" }); };
    for (dom::Node* const node : form_controls(in, form)) {
        auto& control = static_cast<dom::Element&>(*node);
        bool const custom = control.document().form_associated_custom.contains(&control);
        if (control.is_html("fieldset") || control.is_html("output") || control.is_html("object"))
            continue;
        if (in_datalist(control) || dom::forms::actually_disabled(control) || (is_button(control) && &control != submitter))
            continue;
        if (custom) {
            internals_form_entries(in, control, entries);
            continue;
        }
        bool const input = control.is_html("input");
        std::string const type = input ? dom::forms::input_type(control) : std::string();
        std::string const name = attribute_or_empty(control, "name");
        if (type == "image") {
            auto const clicked = in.image_clicks.find(&control);
            std::pair<int, int> const at = clicked == in.image_clicks.end() ? std::pair<int, int> {} : clicked->second;
            std::string const prefix = name.empty() ? std::string() : name + ".";
            add(prefix + "x", std::to_string(at.first));
            add(prefix + "y", std::to_string(at.second));
            continue;
        }
        if (name.empty())
            continue;
        if (control.is_html("select")) {
            for (dom::Element const* const option : selected_options_of(in, control)) {
                if (!dom::forms::actually_disabled(*option))
                    add(name, dom::forms::option_value(*option));
            }
            continue;
        }
        if (type == "checkbox" || type == "radio") {
            if (control_checked_of(in, control))
                add(name, control.has_attribute("value") ? attribute_or_empty(control, "value") : "on");
            continue;
        }
        if (type == "file") {
            // Each chosen file, or with none an empty file of no name.
            std::vector<dom::forms::ChosenFile> const chosen = chosen_files_of(in, control).first;
            js::ArrayObject* const list = file_list_of(in, control);
            for (std::uint32_t i = 0; i < chosen.size() && i < list->length(); ++i) {
                js::Value const file = list->element(i);
                if (file.is_object())
                    entries.push_back({ name, "", static_cast<BlobObject*>(file.as_object()), chosen[i].relative.empty() ? chosen[i].name : chosen[i].relative });
            }
            if (chosen.empty()) {
                auto* const empty = in.interpreter.heap().allocate<BlobObject>(in.prototype("File"));
                empty->is_file = true;
                empty->type = "application/octet-stream";
                entries.push_back({ name, "", empty, "" });
            }
            continue;
        }
        if (type == "hidden" && ascii_ci_equals(name, "_charset_"))
            add(name, encoding == html::Encoding::Windows1252 ? "windows-1252" : "UTF-8");
        else if (control.is_html("textarea"))
            add(name, wrapped_hard(control, control_value_of(in, control)));
        else if (control.is_html("button"))
            add(name, attribute_or_empty(control, "value"));
        else if (type == "submit" && !control.has_attribute("value"))
            add(name, "Submit");
        else
            add(name, control_value_of(in, control));
        if (std::string const direction = attribute_or_empty(control, "dirname"); !direction.empty() && sends_direction(control))
            add(direction, std::string(directionality(in, control)));
    }

    // The form's listeners may add to the list.
    js::Interpreter::Roots const roots(in.interpreter);
    EventObject* const event = in.new_event("FormDataEvent", "formdata", true, false);
    in.interpreter.root(js::Value::object(event));
    event->is_trusted = true;
    event->members.push_back(js::Value::object(&data));
    in.dispatch(*event, in.wrap(form));
    return true;
}

std::string target_of(dom::Element const& element, dom::Element const* submitter)
{
    std::string target;
    dom::Attr const* const own = submitter ? submitter->find_attribute("formtarget") : nullptr;
    if (dom::Attr const* const written = own ? own : element.find_attribute("target")) {
        target = written->value;
    } else {
        // The first base element that names one.
        auto const search = [&target](auto const& self, dom::Node const& node) -> bool {
            for (dom::Node const* const child : node.children()) {
                if (!child->is_element())
                    continue;
                auto const& each = static_cast<dom::Element const&>(*child);
                if (each.is_html("base")) {
                    if (dom::Attr const* const written_there = each.find_attribute("target")) {
                        target = written_there->value;
                        return true;
                    }
                }
                if (self(self, each))
                    return true;
            }
            return false;
        };
        search(search, element.document());
    }
    // A name with a line break and a "<" in it is markup left hanging, which
    // must not carry what follows it into a window's name.
    if (target.find_first_of("\t\n\r") != std::string::npos && target.find('<') != std::string::npos)
        return "_blank";
    return target;
}

void submit_form(Realm::Internals& asking, dom::Element& form, dom::Element* submitter, bool by_submit_method)
{
    Realm::Internals* const owner = realm_of_document(asking, form.document());
    if (!owner || !form.is_connected())
        return;
    Realm::Internals& in = *owner;
    std::vector<dom::Element const*> const& constructing = forms_in_construction();
    if (std::find(constructing.begin(), constructing.end(), &form) != constructing.end())
        return;
    if ((in.sandbox_flags & sandboxing::forms) != 0 || (in.hooks.policy && !in.hooks.policy->sandbox_allows_forms())) {
        in.console("error", "The form was not submitted: this document is sandboxed without 'allow-forms'");
        return;
    }
    if (!by_submit_method && !request_submission(in, form, submitter))
        return;

    html::Encoding const encoding = form_encoding(form);
    js::Interpreter::Roots const roots(in.interpreter);
    js::Object* const data = new_form_data(in);
    in.interpreter.root(js::Value::object(data));
    if (!construct_entry_list(in, form, submitter, *data, encoding) || !form.is_connected())
        return;
    // (Read before anything can collect: the object holds the files.)
    std::vector<FormEntry> const& entries = *entries_of_form_data(*data);

    auto const chosen = [&](std::string_view of_submitter, std::string_view of_form) {
        dom::Attr const* const own = submitter ? submitter->find_attribute(of_submitter) : nullptr;
        dom::Attr const* const written = own ? own : form.find_attribute(of_form);
        return written ? written->value : std::string();
    };
    std::string const method = ascii_lower(chosen("formmethod", "method"));
    if (method == "dialog") {
        for (dom::Node* up = form.parent(); up != nullptr; up = up->parent()) {
            if (!up->is_element() || !static_cast<dom::Element*>(up)->is_html("dialog"))
                continue;
            auto& dialog = static_cast<dom::Element&>(*up);
            if (dialog.has_attribute("open"))
                close_dialog(in, dialog, dialog_result(in, submitter));
            return;
        }
        return;
    }
    bool const post = method == "post";
    std::string const action = chosen("formaction", "action");
    std::optional<net::Url> url = action.empty() ? std::optional<net::Url>(in.url) : net::parse_url(action, &in.base_url());
    if (!url) {
        in.console("error", "The form was not submitted: its action is not an address");
        return;
    }

    std::string const enctype = ascii_lower(chosen("formenctype", "enctype"));
    std::shared_ptr<net::PostedForm> body;
    if (url->scheme == "javascript" || (post && url->scheme == "data")) {
        // The address as it is written.
    } else if (url->scheme == "mailto") {
        std::string text = post && enctype == "text/plain" ? plain_text(entries, encoding) : urlencoded(entries, encoding);
        if (post) {
            std::string escaped;
            for (char const c : text) {
                bool const plain = static_cast<unsigned char>(c) > 0x20 && static_cast<unsigned char>(c) < 0x7F && c != '"' && c != '#' && c != '<'
                    && c != '>' && c != '%' && c != '&';
                if (plain || (c == '%' && enctype != "text/plain") || (c == '&' && enctype != "text/plain")) {
                    escaped += c;
                } else {
                    escaped += '%';
                    escaped += "0123456789ABCDEF"[static_cast<unsigned char>(c) >> 4];
                    escaped += "0123456789ABCDEF"[static_cast<unsigned char>(c) & 15];
                }
            }
            url->query = (url->query && !url->query->empty() ? *url->query + "&" : std::string()) + "body=" + escaped;
        } else {
            std::string headers;
            for (char const c : text)
                headers += c == '+' ? std::string("%20") : std::string(1, c);
            url->query = std::move(headers);
        }
    } else if (!post) {
        url->query = urlencoded(entries, encoding);
    } else {
        body = std::make_shared<net::PostedForm>();
        if (enctype == "multipart/form-data") {
            std::tie(body->body, body->content_type) = multipart_encode(entries, encoding);
        } else {
            bool const plain = enctype == "text/plain";
            std::string const text = plain ? plain_text(entries, encoding) : urlencoded(entries, encoding);
            body->body.assign(text.begin(), text.end());
            body->content_type = plain ? "text/plain" : "application/x-www-form-urlencoded";
        }
        body->origin = document_origin(in).opaque() ? "null" : in.origin_url.serialize_origin();
    }
    if (in.hooks.policy) {
        if (std::optional<std::string> const refused = in.hooks.policy->form_action_refusal(*url)) {
            in.console("error", "The form was not submitted: " + *refused);
            return;
        }
    }

    // A new window opens now, while the reader's act is fresh; a navigation
    // of one there is comes in a task, and only the last one a form planned.
    std::string const target = target_of(form, submitter);
    std::string const rel = dom::forms::attribute_lower(form, "rel");
    Realm::Internals* const there = choose_navigable(in, target);
    if (!there) {
        open_window_for(in, *url, rel.find("noreferrer") != std::string::npos, std::move(body));
        return;
    }
    std::uint64_t const number = in.agent.next_sequence++;
    std::pair<dom::Element const*, Realm::Internals const*> const planned { &form, there };
    // A button's own submission takes the place of any the form still has
    // waiting; submit() only of one bound for the same window.
    if (!by_submit_method)
        std::erase_if(in.agent.planned_submissions, [&form](auto const& waiting) { return waiting.first.first == &form; });
    in.agent.planned_submissions[planned] = number;
    in.post_task([&in, planned, number, target, url = std::move(*url), body = std::move(body)] {
        auto const last = in.agent.planned_submissions.find(planned);
        if (last == in.agent.planned_submissions.end() || last->second != number)
            return;
        in.agent.planned_submissions.erase(last);
        Realm::Internals* const goes = choose_navigable(in, target);
        if (goes && !goes->navigate_from_location(url, in, false, body))
            in.console("error", "A sandboxed document may not navigate that window: " + url.serialize());
    });
}

}
