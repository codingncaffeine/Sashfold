#include "bindings/Internal.h"

// A document that sends its reader on by itself (HTML's shared declarative
// refresh steps): a Refresh response header, or a <meta http-equiv=refresh>.

#include "bindings/NodeSupport.h"
#include "core/Ascii.h"

#include <cmath>

namespace sashfold::bindings {

namespace {

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

struct DeclaredRefresh {
    double seconds = 0;
    std::optional<std::string> url; // none: the document's own
};

// HTML §4.2.5.3, the refresh state's parsing: a time, then the address after
// a separator and perhaps "url=", quoted or not.
std::optional<DeclaredRefresh> parsed_refresh(std::string_view input)
{
    std::size_t at = 0;
    auto const skip_spaces = [&] {
        while (at < input.size() && is_space(input[at]))
            ++at;
    };
    skip_spaces();
    DeclaredRefresh refresh;
    std::size_t const digits = at;
    while (at < input.size() && is_digit(input[at]))
        refresh.seconds = refresh.seconds * 10 + (input[at++] - '0');
    if (at == digits && (at >= input.size() || input[at] != '.'))
        return std::nullopt;
    while (at < input.size() && (is_digit(input[at]) || input[at] == '.'))
        ++at;
    if (at >= input.size())
        return refresh;
    if (input[at] != ';' && input[at] != ',' && !is_space(input[at]))
        return std::nullopt;
    skip_spaces();
    if (at < input.size() && (input[at] == ';' || input[at] == ','))
        ++at;
    skip_spaces();
    if (at >= input.size())
        return refresh;
    std::string_view address = input.substr(at);
    if (address.size() >= 3 && ascii_ci_equals(address.substr(0, 3), "url")) {
        std::size_t after = 3;
        while (after < address.size() && is_space(address[after]))
            ++after;
        if (after < address.size() && address[after] == '=') {
            ++after;
            while (after < address.size() && is_space(address[after]))
                ++after;
            address.remove_prefix(after);
        }
    }
    if (!address.empty() && (address.front() == '"' || address.front() == '\'')) {
        char const quote = address.front();
        address.remove_prefix(1);
        address = address.substr(0, address.find(quote));
    }
    refresh.url = std::string(address);
    return refresh;
}

}

void Realm::Internals::declare_refresh(std::string_view input)
{
    if (refresh_declared)
        return;
    std::optional<DeclaredRefresh> const refresh = parsed_refresh(input);
    if (!refresh)
        return;
    std::optional<net::Url> const target = refresh->url ? net::parse_url(*refresh->url, &base_url()) : url;
    if (!target || target->scheme == "javascript")
        return;
    refresh_declared = true;
    // Farther off than a timer goes: it never comes.
    double const wait = refresh->seconds * 1000;
    if (wait > 2147483647.0)
        return;
    js::Interpreter::Roots const roots(interpreter);
    js::ClosureFunction* const leave = interpreter.new_closure("", 0, {},
        [this, target = *target, generation = load_generation](js::Interpreter&, js::ClosureFunction&, js::Value const&, Args) -> Native {
            if (ended || discarded || generation != load_generation || unloading)
                return js::Value::undefined();
            NavigationManner manner;
            manner.in_place = true;
            navigate_from_location(target, *this, manner);
            return js::Value::undefined();
        });
    interpreter.root(js::Value::object(leave));
    schedule_native(*this, wait, js::Value::object(leave));
}

void Realm::Internals::meta_refresh(dom::Element const& meta)
{
    // (Before the document has loaded, all of them wait for that.)
    if (!load_over || refresh_declared || &meta.document() != document || !meta.is_connected() || !meta.is_html("meta")
        || (sandbox_flags & sandboxing::automatic_features) != 0)
        return;
    dom::Attr const* const equiv = meta.find_attribute("http-equiv");
    dom::Attr const* const content = meta.find_attribute("content");
    if (equiv && content && !content->value.empty() && ascii_ci_equals(equiv->value, "refresh"))
        declare_refresh(content->value);
}

void Realm::Internals::follow_refreshes()
{
    if (!refresh_header.empty())
        declare_refresh(refresh_header);
    // The first of them in the document is the one that counts.
    std::vector<dom::Node*> waiting { document };
    while (!waiting.empty() && !refresh_declared) {
        dom::Node* const node = waiting.back();
        waiting.pop_back();
        if (node->is_element())
            meta_refresh(*static_cast<dom::Element*>(node));
        std::vector<dom::Node*> const& children = node->children();
        waiting.insert(waiting.end(), children.rbegin(), children.rend());
    }
}

void Realm::refresh_after_load(std::string_view header)
{
    // Its bytes stand for the characters of the same numbers.
    std::string text;
    for (char const c : header) {
        auto const byte = static_cast<unsigned char>(c);
        if (byte < 0x80) {
            text += c;
        } else {
            text += static_cast<char>(0xC0 | (byte >> 6));
            text += static_cast<char>(0x80 | (byte & 0x3F));
        }
    }
    m_internals->refresh_header = std::move(text);
}

}
