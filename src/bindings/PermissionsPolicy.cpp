#include "bindings/Internal.h"

// Permissions Policy (https://w3c.github.io/webappsec-permissions-policy/):
// which features a document may use. A page has each feature unless its own
// Permissions-Policy header says otherwise; a frame has one when the
// document around it does, may pass it on to the frame's origin, and the
// frame's own allow attribute or origin takes it up. The features listed
// are those something here is refused by; each is 'self' by default.

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::bindings {

namespace {

constexpr std::string_view known_features[] = { "camera", "display-capture", "microphone", "publickey-credentials-create", "publickey-credentials-get" };

std::string origin_of(Realm::Internals const& in) { return in.origin_url.serialize_origin(); }

bool known(std::string_view feature)
{
    return std::find(std::begin(known_features), std::end(known_features), feature) != std::end(known_features);
}

std::string_view trimmed(std::string_view text)
{
    auto const blank = [](char c) { return c == ' ' || c == '\t'; };
    while (!text.empty() && blank(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && blank(text.back()))
        text.remove_suffix(1);
    return text;
}

// Whether an allowlist's token names the origin (§9.5). In a header a
// keyword is bare; in the allow attribute it is in single quotes. `src` is
// the origin a frame's own address names (see declared_origin).
bool names_origin(std::string_view token, std::string const& origin, std::string const& self, std::string const& src)
{
    if (token == "*")
        return true;
    if (token == "'self'")
        return origin != "null" && origin == self;
    if (token == "'src'")
        return origin != "null" && origin == src;
    if (token == "'none'")
        return false;
    std::optional<net::Url> const url = net::parse_url(token);
    return url && url->serialize_origin() != "null" && url->serialize_origin() == origin;
}

// The tokens a Permissions-Policy header gives a feature, as the allow
// attribute would write them; nothing when it is silent. The header is a
// structured dictionary (RFC 9651) whose members are lists, tokens or
// strings: `camera=(self "https://example.org"), microphone=()`. The last
// member of a name is the one that counts.
std::optional<std::vector<std::string>> declared_by_header(std::string_view header, std::string_view feature)
{
    std::optional<std::vector<std::string>> found;
    std::size_t at = 0;
    while (at < header.size()) {
        // One member: to the next comma outside a list and a string.
        std::size_t end = at;
        int depth = 0;
        bool quoted = false;
        for (; end < header.size(); ++end) {
            char const c = header[end];
            if (quoted) {
                if (c == '\\')
                    ++end;
                else if (c == '"')
                    quoted = false;
            } else if (c == '"') {
                quoted = true;
            } else if (c == '(') {
                ++depth;
            } else if (c == ')') {
                --depth;
            } else if (c == ',' && depth <= 0) {
                break;
            }
        }
        end = std::min(end, header.size());
        std::string_view const member = trimmed(header.substr(at, end - at));
        at = end + 1;
        std::size_t const equals = member.find('=');
        if (equals == std::string_view::npos || trimmed(member.substr(0, equals)) != feature)
            continue;
        std::string_view value = trimmed(member.substr(equals + 1));
        if (!value.empty() && value.front() == '(') {
            std::size_t const close = value.find(')');
            if (close == std::string_view::npos)
                continue; // not a list after all: the member says nothing
            value = value.substr(1, close - 1);
        } else {
            value = trimmed(value.substr(0, value.find(';')));
        }
        std::vector<std::string> tokens;
        while (!(value = trimmed(value)).empty()) {
            if (value.front() == '"') {
                std::size_t const close = value.find('"', 1);
                if (close == std::string_view::npos)
                    break;
                tokens.emplace_back(value.substr(1, close - 1));
                value.remove_prefix(close + 1);
                continue;
            }
            std::size_t const space = std::min(value.find(' '), value.size());
            std::string_view const word = value.substr(0, space);
            tokens.push_back(word == "self" || word == "src" ? "'" + std::string(word) + "'" : std::string(word));
            value.remove_prefix(space);
        }
        found = std::move(tokens);
    }
    return found;
}

// The same from a frame's allow attribute (§9.8, "parse policy directive");
// a feature named alone is given to the frame's own origin.
std::optional<std::vector<std::string>> declared_by_container(dom::Element const& container, std::string_view feature)
{
    dom::Attr const* const allow = container.find_attribute("allow");
    if (allow == nullptr)
        return std::nullopt;
    std::string_view rest = allow->value;
    while (!rest.empty()) {
        std::size_t const semicolon = rest.find(';');
        std::vector<std::string> tokens = split_tokens(rest.substr(0, semicolon));
        rest = semicolon == std::string_view::npos ? std::string_view() : rest.substr(semicolon + 1);
        if (tokens.empty() || tokens.front() != feature)
            continue;
        tokens.erase(tokens.begin());
        if (tokens.empty())
            tokens.emplace_back("'src'");
        return tokens;
    }
    return std::nullopt;
}

// The origin a frame was given by the document around it (§9.8, "get the
// declared origin"): its src's, or that document's own where the frame has
// none or a blank one. Not where the frame has gone since: what was let to one
// site is not its to hand to another by a redirect or a link.
std::string declared_origin(Realm::Internals& parent, dom::Element const& container)
{
    dom::Attr const* const src = container.find_attribute("src");
    if (src == nullptr || container.find_attribute("srcdoc") != nullptr)
        return origin_of(parent);
    std::optional<net::Url> const url = net::parse_url(src->value, &parent.base_url());
    if (!url || url->scheme == "about" || url->scheme == "javascript")
        return origin_of(parent);
    return url->serialize_origin();
}

bool any_names(std::vector<std::string> const& tokens, std::string const& origin, std::string const& self, std::string const& src = {})
{
    return std::any_of(tokens.begin(), tokens.end(), [&](std::string const& token) { return names_origin(token, origin, self, src); });
}

// What the document has from outside (§9.7): everything, for a page.
bool inherited(Realm::Internals& in, std::string_view feature)
{
    if (in.parent_realm == nullptr)
        return true;
    Realm::Internals& parent = *in.parent_realm;
    std::string const mine = origin_of(in);
    std::string const theirs = origin_of(parent);
    if (!feature_enabled(parent, feature))
        return false;
    if (std::optional<std::vector<std::string>> const declared = declared_by_header(parent.hooks.permissions_policy, feature);
        declared && !any_names(*declared, mine, theirs))
        return false;
    if (in.frame_element != nullptr) {
        if (std::optional<std::vector<std::string>> const allowed = declared_by_container(*in.frame_element, feature))
            return any_names(*allowed, mine, theirs, declared_origin(parent, *in.frame_element));
    }
    return mine != "null" && mine == theirs;
}

// Whether the feature is enabled in the document for an origin (§9.9).
bool enabled_for(Realm::Internals& in, std::string_view feature, std::string const& origin)
{
    if (!inherited(in, feature))
        return false;
    std::string const mine = origin_of(in);
    if (std::optional<std::vector<std::string>> const declared = declared_by_header(in.hooks.permissions_policy, feature))
        return any_names(*declared, origin, mine);
    return origin == mine;
}

js::Value strings_of(Realm::Internals& in, std::vector<std::string> const& texts)
{
    js::Heap::NoCollect const guard(in.interpreter.heap());
    js::Object* const list = in.interpreter.new_array();
    for (std::size_t i = 0; i < texts.size(); ++i)
        static_cast<void>(in.interpreter.create_data_property(*list, in.interpreter.key(std::to_string(i)), in.string(texts[i]), false));
    return js::Value::object(list);
}

}

bool feature_enabled(Realm::Internals& in, std::string_view feature)
{
    return enabled_for(in, feature, origin_of(in));
}

void install_permissions_policy(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Object* const policy = define_interface(in, "PermissionsPolicy", nullptr);
    define_operation(interpreter, *policy, "allowsFeature", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const feature = internals.to_utf8(js::argument(args, 0));
        if (!feature)
            return std::nullopt;
        std::string origin = origin_of(internals);
        if (js::Value const given = js::argument(args, 1); !given.is_undefined()) {
            std::optional<std::string> const text = internals.to_utf8(given);
            if (!text)
                return std::nullopt;
            std::optional<net::Url> const url = net::parse_url(*text);
            if (!url)
                return js::Value::boolean(false);
            origin = url->serialize_origin();
        }
        return js::Value::boolean(known(*feature) && enabled_for(internals, *feature, origin));
    });
    define_operation(interpreter, *policy, "features", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        return strings_of(internals_of(interp), { std::begin(known_features), std::end(known_features) });
    });
    define_operation(interpreter, *policy, "allowedFeatures", 0, [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::vector<std::string> allowed;
        for (std::string_view const feature : known_features) {
            if (feature_enabled(internals, feature))
                allowed.emplace_back(feature);
        }
        return strings_of(internals, allowed);
    });
    define_operation(interpreter, *policy, "getAllowlistForFeature", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const feature = internals.to_utf8(js::argument(args, 0));
        if (!feature)
            return std::nullopt;
        std::vector<std::string> list;
        if (known(*feature) && inherited(internals, *feature)) {
            std::string const mine = origin_of(internals);
            for (std::string const& token : declared_by_header(internals.hooks.permissions_policy, *feature).value_or(std::vector<std::string> { "'self'" }))
                list.push_back(token == "'self'" ? mine : token);
        }
        return strings_of(internals, list);
    });
    define_getter(in, *in.prototype("Document"), "permissionsPolicy", [](js::Interpreter& interp, js::Value const&, Args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        return js::Value::object(same_object(internals, "document.permissionsPolicy", [&] {
            return interp.heap().allocate<PlainPlatformObject>(internals.prototype("PermissionsPolicy"), internals.realm_record);
        }));
    });
}

}
