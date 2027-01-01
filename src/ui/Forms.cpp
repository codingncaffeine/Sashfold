#include "ui/Forms.h"

#include <fstream>
#include <iterator>

#include "core/Ascii.h"
#include "dom/Dom.h"
#include "dom/Forms.h"
#include "html/DocumentBase.h"
#include "platform/ReadFile.h"

namespace sashfold::ui {

namespace {

using layout::ControlKind;

template<typename Visit>
void for_each_element(dom::Node const& node, Visit const& visit)
{
    for (dom::Node const* child : node.children()) {
        if (!child->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*child);
        visit(element);
        for_each_element(element, visit);
    }
}

template<typename Match>
dom::Element const* find_element(dom::Node const& node, Match const& match)
{
    for (dom::Node const* child : node.children()) {
        if (!child->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*child);
        if (match(element))
            return &element;
        if (dom::Element const* found = find_element(element, match))
            return found;
    }
    return nullptr;
}

bool is_form_associated(dom::Element const& element)
{
    return element.is_html("input") || element.is_html("button") || element.is_html("select")
        || element.is_html("textarea");
}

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

// Newlines travel as CRLF in a form's data set.
std::string with_crlf(std::string const& text)
{
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        char const c = text[i];
        if (c == '\r') {
            out += "\r\n";
            if (i + 1 < text.size() && text[i + 1] == '\n')
                ++i;
        } else if (c == '\n') {
            out += "\r\n";
        } else {
            out += c;
        }
    }
    return out;
}

} // namespace

dom::Element const* element_by_id(dom::Document const& document, std::string_view id)
{
    if (id.empty())
        return nullptr;
    return find_element(document, [&](dom::Element const& element) {
        dom::Attr const* attribute = element.find_attribute("id");
        return attribute && attribute->value == id;
    });
}

dom::Element const* form_owner(dom::Element const& control, dom::Document const&)
{
    return dom::forms::form_owner(control);
}

std::vector<FormField> form_data_set(dom::Element const& form, dom::Element const* submitter,
    layout::ControlStates const* states)
{
    std::vector<FormField> fields;
    // (A control outside the form can be one of it, by its form attribute.)
    for_each_element(form.root(), [&](dom::Element const& element) {
        if (dom::forms::form_owner(element) != &form)
            return;
        // A form-associated custom element gives what its ElementInternals
        // set: a value under its name, or entries named by themselves.
        dom::Document const& document = element.document();
        if (document.form_associated_custom.contains(&element)) {
            auto const given = document.internals_form_values.find(&element);
            if (given == document.internals_form_values.end() || dom::forms::actually_disabled(element))
                return;
            if (given->second.is_list) {
                for (auto const& [entry_name, entry_value] : given->second.entries)
                    fields.push_back(FormField { entry_name, with_crlf(entry_value) });
            } else if (dom::Attr const* const own = element.find_attribute("name"); own && !own->value.empty()) {
                fields.push_back(FormField { own->value, with_crlf(given->second.value) });
            }
            return;
        }
        if (!is_form_associated(element) || dom::forms::actually_disabled(element))
            return;
        dom::Attr const* name = element.find_attribute("name");
        if (!name || name->value.empty())
            return;
        ControlKind const kind = layout::control_kind(element);
        std::string value;
        switch (kind) {
        case ControlKind::Submit:
        case ControlKind::Button:
            if (&element != submitter)
                return;
            value = element.is_html("button") ? attribute_or(element, "value", "")
                                              : attribute_or(element, "value", "Submit");
            break;
        case ControlKind::Checkbox:
        case ControlKind::Radio:
            if (!layout::control_checked(element, states))
                return;
            value = layout::control_value(element, states);
            break;
        case ControlKind::Select:
            // Every selected option that is not disabled is an entry.
            for (dom::Element const* const option : layout::selected_options(element, states)) {
                if (!dom::forms::actually_disabled(*option))
                    fields.push_back(FormField { name->value, with_crlf(dom::forms::option_value(*option)) });
            }
            return;
        case ControlKind::File: {
            layout::ControlState const* const state = states ? states->find(element) : nullptr;
            if (!state || state->files.empty()) {
                fields.push_back(FormField { name->value, "", true, "", nullptr, "application/octet-stream" });
            } else {
                for (dom::forms::ChosenFile const& file : state->files) {
                    std::string const sent_name = file.relative.empty() ? file.name : file.relative;
                    fields.push_back(FormField { name->value, sent_name, true, sent_name, file.file,
                        file.type.empty() ? "application/octet-stream" : file.type });
                }
            }
            return;
        }
        default:
            value = with_crlf(layout::control_value(element, states));
            break;
        }
        fields.push_back(FormField { name->value, std::move(value) });
    });
    return fields;
}

std::string urlencode_form(std::vector<FormField> const& fields)
{
    auto const encode = [](std::string const& text, std::string& out) {
        for (char const raw : text) {
            auto const c = static_cast<unsigned char>(raw);
            if (c == ' ') {
                out += '+';
            } else if (is_ascii_alphanumeric(c) || c == '*' || c == '-' || c == '.' || c == '_') {
                out += raw;
            } else {
                out += '%';
                out += "0123456789ABCDEF"[c >> 4];
                out += "0123456789ABCDEF"[c & 15];
            }
        }
    };
    std::string out;
    for (FormField const& field : fields) {
        if (!out.empty())
            out += '&';
        encode(field.name, out);
        out += '=';
        encode(field.value, out);
    }
    return out;
}

std::optional<net::Url> get_submission_url(dom::Element const& form, dom::Element const* submitter,
    layout::ControlStates const* states, net::Url const& document_url)
{
    // Where a GET lands is what its submission asks for; a form that posts
    // is not submitted by an address alone.
    std::optional<FormSubmission> asked = form_submission(form, submitter, states, document_url);
    if (!asked || asked->post)
        return std::nullopt;
    return std::move(asked->url);
}

std::string multipart_boundary_for(std::vector<FormField> const& fields)
{
    // A boundary is any text no part holds. This one is made of the fields'
    // own bytes, so the same form gives the same body, and lengthened until
    // nothing in the form contains it.
    std::uint32_t hash = 2166136261u;
    auto const mix = [&hash](std::string const& text) {
        for (char const c : text) {
            hash ^= static_cast<unsigned char>(c);
            hash *= 16777619u;
        }
        hash ^= 0xff;
        hash *= 16777619u;
    };
    for (FormField const& field : fields) {
        mix(field.name);
        mix(field.value);
    }
    std::string boundary = "----SashfoldFormBoundary";
    for (int nibble = 0; nibble < 8; ++nibble)
        boundary += "0123456789abcdef"[(hash >> (4 * nibble)) & 15u];
    auto const held = [&] {
        for (FormField const& field : fields) {
            if (field.name.find(boundary) != std::string::npos || field.value.find(boundary) != std::string::npos)
                return true;
        }
        return false;
    };
    while (held())
        boundary += 'x';
    return boundary;
}

std::string multipart_form(std::vector<FormField> const& fields, std::string const& boundary)
{
    std::string out;
    auto const escaped = [](std::string const& text) {
        std::string escaped_text;
        for (char const c : text) {
            if (c == '"')
                escaped_text += "%22";
            else if (c == '\n')
                escaped_text += "%0A";
            else if (c == '\r')
                escaped_text += "%0D";
            else
                escaped_text += c;
        }
        return escaped_text;
    };
    for (FormField const& field : fields) {
        out += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + escaped(field.name) + "\"";
        if (field.is_file)
            out += "; filename=\"" + escaped(field.filename) + "\"\r\nContent-Type: " + field.type;
        out += "\r\n\r\n" + field.value + "\r\n";
    }
    out += "--" + boundary + "--\r\n";
    return out;
}

std::string plain_text_form(std::vector<FormField> const& fields)
{
    std::string out;
    for (FormField const& field : fields)
        out += field.name + "=" + field.value + "\r\n";
    return out;
}

std::optional<FormSubmission> form_submission(dom::Element const& form, dom::Element const* submitter,
    layout::ControlStates const* states, net::Url const& document_url)
{
    std::string method = lowercase(attribute_or(form, "method", "get"));
    std::string action = attribute_or(form, "action", "");
    std::string enctype = lowercase(attribute_or(form, "enctype", ""));
    if (submitter) {
        if (dom::Attr const* own = submitter->find_attribute("formmethod"))
            method = lowercase(own->value);
        if (dom::Attr const* own = submitter->find_attribute("formaction"))
            action = own->value;
        if (dom::Attr const* own = submitter->find_attribute("formenctype"))
            enctype = lowercase(own->value);
    }
    if (method == "dialog")
        return std::nullopt;
    // Anything that is not post is get: the invalid value default.
    bool const post = method == "post";
    // An action is resolved against the document base URL; with none, the
    // form goes to its document's own URL, whatever a base element says
    // (HTML §4.10.21.3).
    net::Url const base = html::document_base_url(form.document(), document_url);
    std::optional<net::Url> url = action.empty() ? std::optional<net::Url>(document_url) : net::parse_url(action, &base);
    if (!url)
        return std::nullopt;
    std::vector<FormField> const fields = form_data_set(form, submitter, states);
    FormSubmission submission;
    submission.post = post;
    url->fragment.reset();
    if (!post) {
        url->query = urlencode_form(fields);
        submission.url = std::move(*url);
        return submission;
    }
    submission.url = std::move(*url);
    std::string text;
    if (enctype == "multipart/form-data") {
        // The files' bytes, as they are now (each read whole: what is sent
        // is what the file holds when the form goes).
        std::vector<FormField> with_files = fields;
        for (FormField& field : with_files) {
            if (!field.is_file)
                continue;
            field.value.clear();
            if (!field.file)
                continue;
            if (std::shared_ptr<platform::HeldFile> const file = field.file->open(platform::FileAtHand::As::ItIsNow).file) {
                field.value.resize(static_cast<std::size_t>(file->size()));
                field.value.resize(file->read(0, reinterpret_cast<std::uint8_t*>(field.value.data()), field.value.size()));
            }
        }
        std::string const boundary = multipart_boundary_for(with_files);
        text = multipart_form(with_files, boundary);
        submission.content_type = "multipart/form-data; boundary=" + boundary;
    } else if (enctype == "text/plain") {
        text = plain_text_form(fields);
        submission.content_type = "text/plain";
    } else {
        text = urlencode_form(fields);
        submission.content_type = "application/x-www-form-urlencoded";
    }
    submission.body.assign(text.begin(), text.end());
    return submission;
}

dom::Element const* default_submitter(dom::Element const& form)
{
    return find_element(form.root(), [&form](dom::Element const& element) {
        return (element.is_html("input") || element.is_html("button"))
            && layout::control_kind(element) == ControlKind::Submit
            && !element.has_attribute("disabled") && dom::forms::form_owner(element) == &form;
    });
}

namespace {

// The controls under a node in the order the flat tree draws them: a
// host's shadow tree in its place, a slot's assigned nodes in the slot's.
void collect_focusable(dom::Node const& node, std::vector<dom::Element const*>& controls)
{
    for (dom::Node const* child : dom::flat_children(node)) {
        if (!child->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*child);
        if (layout::is_control(element) && !element.has_attribute("disabled"))
            controls.push_back(&element);
        collect_focusable(element, controls);
    }
}

}

std::vector<dom::Element const*> focusable_controls(dom::Document const& document)
{
    // Tab reaches the fields inside components as it reaches any other
    // (HTML §6.6.3: the order is the flat tree's).
    std::vector<dom::Element const*> controls;
    collect_focusable(document, controls);
    return controls;
}

dom::Element const* control_named(dom::Document const& document, std::string_view name)
{
    return find_element(document, [&](dom::Element const& element) {
        if (!is_form_associated(element))
            return false;
        dom::Attr const* attribute = element.find_attribute("name");
        return attribute && attribute->value == name;
    });
}

}
