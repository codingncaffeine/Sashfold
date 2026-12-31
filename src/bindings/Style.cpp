#include "bindings/NodeSupport.h"

// CSSOM for the page: element.style over the style attribute, the
// computed style getComputedStyle answers, classList and the other token
// lists, dataset, and the CSS namespace object. The style attribute is
// re-parsed on every access and written back declaration by declaration,
// so what a script sets is what the cascade reads.

#include "core/Unicode.h"
#include "core/Ascii.h"
#include "css/Animation.h"
#include "css/FontFeatures.h"
#include "css/Parser.h"
#include "bindings/Shorthands.h"
#include "bindings/SpecifiedValue.h"
#include "css/Alignment.h"
#include "css/AnchorStyle.h"
#include "css/RegisteredProperties.h"
#include "css/ShapeOutside.h"
#include "css/StyleResolver.h"
#include "css/Stylesheets.h"
#include "css/Token.h"

#include <algorithm>
#include <functional>
#include <cctype>
#include <cmath>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sashfold::bindings {

namespace {

// --- Serialization ------------------------------------------------------------------

void serialize_values(std::vector<css::ComponentValue> const& values, std::string& out);
std::string identifier_text(std::string_view text);

// A hash's name with what no name may hold escaped (CSSOM §2.1, "serialize
// a name"): unlike an identifier it may start with a digit — #123 is a
// colour.
std::string name_text(std::string_view text)
{
    std::string out;
    for (char const ch : text) {
        unsigned char const c = static_cast<unsigned char>(ch);
        if (c >= 0x80 || c == '-' || c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            out += ch;
        } else if (c < 0x20 || c == 0x7f) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\%x ", static_cast<unsigned>(c));
            out += buffer;
        } else {
            out += '\\';
            out += ch;
        }
    }
    return out;
}

// A token as text that reads back as the same token: an identifier, a
// function's or an at-rule's name, a hash and a unit with their escapes
// (`.h-\[40px\]` must not come back as `.h-[40px]`, an attribute selector).
void serialize_token(css::Token const& token, std::string& out)
{
    using Type = css::Token::Type;
    switch (token.type) {
    case Type::Ident: out += identifier_text(token.value); break;
    case Type::Function: out += identifier_text(token.value) + "("; break;
    case Type::AtKeyword: out += "@" + identifier_text(token.value); break;
    case Type::Hash:
        out += "#" + (token.hash_type == css::Token::HashType::Id ? identifier_text(token.value) : name_text(token.value));
        break;
    case Type::String: {
        out += '"';
        for (char const c : token.value) {
            if (c == '"' || c == '\\')
                out += '\\';
            out += c;
        }
        out += '"';
        break;
    }
    case Type::BadString:
    case Type::BadUrl:
        break;
    case Type::Url: out += "url(" + token.value + ")"; break;
    case Type::Delim: append_utf8(out, token.delim); break;
    case Type::Number: out += js::number_to_utf8(token.numeric_value); break;
    case Type::Percentage: out += js::number_to_utf8(token.numeric_value) + "%"; break;
    case Type::Dimension: out += js::number_to_utf8(token.numeric_value) + identifier_text(token.unit); break;
    case Type::UnicodeRange: break;
    case Type::Whitespace: out += ' '; break;
    case Type::CDO: out += "<!--"; break;
    case Type::CDC: out += "-->"; break;
    case Type::Colon: out += ':'; break;
    case Type::Semicolon: out += ';'; break;
    case Type::Comma: out += ','; break;
    case Type::OpenSquare: out += '['; break;
    case Type::CloseSquare: out += ']'; break;
    case Type::OpenParen: out += '('; break;
    case Type::CloseParen: out += ')'; break;
    case Type::OpenBrace: out += '{'; break;
    case Type::CloseBrace: out += '}'; break;
    case Type::EndOfFile: break;
    }
}

// Set while a specified value of a standard property is written: its math
// functions are simplified (css-values-4 §10.13). A custom property's value,
// a selector and a rule's prelude are written as they stand.
thread_local bool t_simplify_math = false;
// Set while a standard property's value that waits on no var() is written:
// its tokens take their canonical form (a space after a comma, a hash as
// its color, a URL as a string). A value with a var() in it is written as
// it stands (css-variables-1 §3.2), and so is a custom property's.
thread_local bool t_canonical = false;

// A hash that is a color, as the color it is (CSSOM §6.7.2, css-color-4
// §15.2): rgb(), or rgba() when it is not opaque. nullopt when the hash
// is not three, four, six or eight hexadecimal digits.
std::optional<std::string> hex_color_text(std::string_view digits)
{
    if (digits.size() != 3 && digits.size() != 4 && digits.size() != 6 && digits.size() != 8)
        return std::nullopt;
    unsigned channels[4] = { 0, 0, 0, 255 };
    bool const brief = digits.size() < 6;
    for (std::size_t i = 0; i < digits.size(); ++i) {
        char const c = digits[i];
        unsigned const digit = c >= '0' && c <= '9' ? static_cast<unsigned>(c - '0')
            : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a') + 10
            : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A') + 10
                                   : 16;
        if (digit == 16)
            return std::nullopt;
        if (brief)
            channels[i] = digit * 17;
        else
            channels[i / 2] = i % 2 == 0 ? digit * 16 : (channels[i / 2] & 0xF0u) + digit;
    }
    std::string out = channels[3] == 255 ? "rgb(" : "rgba(";
    out += std::to_string(channels[0]) + ", " + std::to_string(channels[1]) + ", " + std::to_string(channels[2]);
    if (channels[3] != 255) {
        // Two decimals when they give the byte back, three otherwise.
        double alpha = std::round(channels[3] / 2.55) / 100;
        if (std::lround(alpha * 255) != static_cast<long>(channels[3]))
            alpha = std::round(channels[3] / 0.255) / 1000;
        out += ", " + js::number_to_utf8(alpha);
    }
    return out + ")";
}

void serialize_values(std::vector<css::ComponentValue> const& values, std::string& out)
{
    for (std::size_t at = 0; at < values.size(); ++at) {
        css::ComponentValue const& value = values[at];
        if (value.is_token()) {
            // A standard property's value in its canonical form: a comma
            // with a space after it and none before, a hash as its color.
            if (t_canonical) {
                using Type = css::Token::Type;
                if (value.is_token(Type::Whitespace) && at + 1 < values.size() && values[at + 1].is_token(Type::Comma))
                    continue;
                if (value.is_token(Type::Url)) {
                    // CSSOM §2.1 "serialize a URL": the function with its string.
                    out += "url(\"";
                    for (char const c : value.token().value) {
                        if (c == '"' || c == '\\')
                            out += '\\';
                        out += c;
                    }
                    out += "\")";
                    continue;
                }
                if (value.is_token(Type::Comma)) {
                    out += at + 1 < values.size() && !values[at + 1].is_token(Type::Whitespace) ? ", " : ",";
                    continue;
                }
                if (value.is_token(Type::Hash)) {
                    if (std::optional<std::string> const color = hex_color_text(value.token().value)) {
                        out += *color;
                        continue;
                    }
                }
            }
            serialize_token(value.token(), out);
        } else if (value.is_function()) {
            if (t_simplify_math && is_math_function(value.function().name)) {
                if (std::optional<std::string> const text = math_function_text(value.function())) {
                    out += *text;
                    continue;
                }
            }
            out += identifier_text(value.function().name) + "(";
            serialize_values(value.function().values, out);
            out += ")";
        } else {
            css::SimpleBlock const& block = value.block();
            out += block.open == css::Token::Type::OpenBrace ? '{' : block.open == css::Token::Type::OpenSquare ? '[' : '(';
            serialize_values(block.values, out);
            out += block.open == css::Token::Type::OpenBrace ? '}' : block.open == css::Token::Type::OpenSquare ? ']' : ')';
        }
    }
}

std::string value_text(css::Declaration const& declaration)
{
    std::string out;
    serialize_values(declaration.value, out);
    std::size_t start = 0;
    std::size_t end = out.size();
    while (start < end && out[start] == ' ')
        ++start;
    while (end > start && out[end - 1] == ' ')
        --end;
    return out.substr(start, end - start);
}

std::optional<std::vector<std::string>> shorthand_parts(std::string const& name);
std::string specified_text(css::Declaration const& declaration);
std::string sides_text(std::string const& top, std::string const& right, std::string const& bottom, std::string const& left);

// A block's text as the declarations a script reads from it: one a
// longhand it holds, a shorthand wherever one says what its longhands
// hold (CSSOM §6.7.2, "serialize a CSS declaration block").
// `kept`: the text is where the declarations are kept (a style
// attribute), so whatever was written whole stays as it was written.
std::string block_text(std::vector<css::Declaration> const& declarations, bool kept = false);

// The declarations one by one as they are kept, each as it was written.
std::string serialize_declarations(std::vector<css::Declaration> const& declarations)
{
    std::string out;
    for (css::Declaration const& declaration : declarations) {
        if (!out.empty())
            out += ' ';
        out += declaration.name + ": " + value_text(declaration);
        if (declaration.important)
            out += " !important";
        out += ';';
    }
    return out;
}

// A declaration block's text as the declarations it holds (css-syntax-3
// §5.4.4 with CSSOM §6.6): one that is not a valid value of a property
// read here is no declaration at all, and is never seen again. One that
// waits on a var() cannot be judged and stays. The last texts read are
// kept: a script reads an element's style many times over between changes.
std::vector<css::Declaration> valid_declarations(std::string_view text)
{
    struct Kept {
        std::string text;
        std::vector<css::Declaration> declarations;
    };
    thread_local std::vector<Kept> kept;
    for (std::size_t i = 0; i < kept.size(); ++i) {
        if (kept[i].text == text) {
            if (i != 0)
                std::rotate(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(i), kept.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            return kept.front().declarations;
        }
    }
    std::vector<css::Declaration> declarations = css::parse_declaration_list(text);
    auto const waits = [](auto const& self, std::vector<css::ComponentValue> const& values) -> bool {
        return std::any_of(values.begin(), values.end(), [&](css::ComponentValue const& value) {
            if (value.is_function())
                return ascii_ci_equals(value.function().name, "var") || ascii_ci_equals(value.function().name, "env")
                    || ascii_ci_equals(value.function().name, "attr") || self(self, value.function().values);
            return value.is_block() && self(self, value.block().values);
        });
    };
    std::erase_if(declarations, [&](css::Declaration const& declaration) {
        return !declaration.name.starts_with("--") && !declaration.value.empty() && !waits(waits, declaration.value)
            && !css::declaration_is_supported(declaration.name, declaration.value);
    });
    if (kept.size() >= 32)
        kept.pop_back();
    kept.insert(kept.begin(), Kept { std::string(text), declarations });
    return declarations;
}

std::vector<css::Declaration> declarations_of(dom::Element const& element)
{
    dom::Attr const* attribute = element.find_attribute("style");
    if (!attribute)
        return {};
    return valid_declarations(attribute->value);
}

void write_declarations(Realm::Internals& in, dom::Element& element, std::vector<css::Declaration> const& declarations)
{
    if (declarations.empty()) {
        if (element.has_attribute("style"))
            set_attribute(in, element, "style", "");
    } else {
        set_attribute(in, element, "style", block_text(declarations, true));
    }
    // The CSSOM wrote it: not inline style, so a style policy lets it be.
    for (dom::Attr& attribute : element.attributes()) {
        if (attribute.local_name == "style" && attribute.prefix.empty())
            attribute.from_cssom = true;
    }
}

// camelCase to the dashed property name; cssFloat is float.
std::string css_property_name(std::string_view camel)
{
    if (camel == "cssFloat")
        return "float";
    std::string out;
    for (char const c : camel) {
        if (c >= 'A' && c <= 'Z') {
            out += '-';
            out += static_cast<char>(c - 'A' + 'a');
        } else {
            out += c;
        }
    }
    // -webkit-foo is written webkitFoo: the leading dash comes back.
    if (out.starts_with("webkit-") || out.starts_with("moz-") || out.starts_with("ms-"))
        out = "-" + out;
    return out;
}

// The name a declaration is kept under: lowercase, and a vendor-prefixed
// alias as its standard property, as the parser keeps it, so that a value
// set or read through the alias is the standard property's.
std::string declaration_key(std::string const& name)
{
    // A custom property's name is case-sensitive (css-variables-1 §2).
    if (name.starts_with("--"))
        return name;
    std::string const lower = ascii_lower(name);
    if (std::optional<std::string_view> const standard = css::property_alias_of(lower))
        return std::string(*standard);
    return lower;
}

// The legacy shorthands page-break-before, -after and -inside (css-break-3
// §3.4): each sets and reads one break longhand, `always` standing for
// `page`; a value they cannot say reads as nothing.
std::optional<std::string> legacy_break_longhand(std::string const& lower)
{
    if (lower == "page-break-before")
        return "break-before";
    if (lower == "page-break-after")
        return "break-after";
    if (lower == "page-break-inside")
        return "break-inside";
    return std::nullopt;
}

bool edit_declaration(std::vector<css::Declaration>& declarations, std::string const& name, std::string const& value, bool important);
std::optional<std::string> part_of_shorthand(css::Declaration const& declaration, std::string const& part);

std::optional<bool> edit_legacy_break(std::vector<css::Declaration>& declarations, std::string const& lower,
    std::string const& value, bool important)
{
    std::optional<std::string> const longhand = legacy_break_longhand(lower);
    if (!longhand)
        return std::nullopt;
    if (value.empty())
        return edit_declaration(declarations, *longhand, value, important);
    std::string_view text = value;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n'))
        text.remove_suffix(1);
    std::string const word = ascii_lower(std::string(text));
    bool const inside = lower == "page-break-inside";
    bool const known = word == "auto" || word == "avoid"
        || (!inside && (word == "left" || word == "right" || word == "always"));
    if (!known)
        return false;
    return edit_declaration(declarations, *longhand, word == "always" ? "page" : word, important);
}

// The longhands `all` sets: every property but direction and unicode-bidi
// (css-cascade-5 §3.1).
std::vector<std::string_view> const& all_longhands();

// The longhands a name stands for: a shorthand's, `all`'s; null for a
// longhand.
std::vector<std::string_view> const* longhand_names(std::string_view name)
{
    return name == "all" ? &all_longhands() : css::shorthand_longhands(name);
}

std::optional<std::vector<css::Declaration>> longhands_of(css::Declaration const& declaration);

// The properties that say one thing by the box's sides or by the flow of
// the text are a group (css-logical-1 §4): which group a longhand is of,
// and which of the two ways it says it. No group for any other property.
struct LogicalGroup {
    std::string group;
    bool by_flow = false;
};

std::optional<LogicalGroup> logical_group(std::string_view name)
{
    static constexpr std::string_view sides[] = { "-top", "-right", "-bottom", "-left" };
    static constexpr std::string_view flows[] = { "-block-start", "-block-end", "-inline-start", "-inline-end" };
    for (std::string_view const box : { "margin", "padding", "scroll-margin", "scroll-padding", "inset" }) {
        if (!name.starts_with(box))
            continue;
        std::string_view const rest = name.substr(box.size());
        if (std::find(std::begin(sides), std::end(sides), rest) != std::end(sides))
            return LogicalGroup { std::string(box), false };
        if (std::find(std::begin(flows), std::end(flows), rest) != std::end(flows))
            return LogicalGroup { std::string(box), true };
    }
    if (name == "top" || name == "right" || name == "bottom" || name == "left")
        return LogicalGroup { "inset", false };
    if (name.starts_with("border-")) {
        for (std::string_view const part : { "-width", "-style", "-color" }) {
            if (!name.ends_with(part))
                continue;
            std::string_view const side = name.substr(6, name.size() - 6 - part.size());
            std::string const dashed = "-" + std::string(side);
            if (std::find(std::begin(sides), std::end(sides), dashed) != std::end(sides))
                return LogicalGroup { "border" + std::string(part), false };
            if (std::find(std::begin(flows), std::end(flows), dashed) != std::end(flows))
                return LogicalGroup { "border" + std::string(part), true };
        }
        for (std::string_view const corner : { "top-left", "top-right", "bottom-right", "bottom-left" }) {
            if (name == "border-" + std::string(corner) + "-radius")
                return LogicalGroup { "border-radius", false };
        }
        for (std::string_view const corner : { "start-start", "start-end", "end-start", "end-end" }) {
            if (name == "border-" + std::string(corner) + "-radius")
                return LogicalGroup { "border-radius", true };
        }
    }
    static constexpr std::tuple<std::string_view, std::string_view, bool> others[] = { { "width", "size", false },
        { "height", "size", false }, { "block-size", "size", true }, { "inline-size", "size", true }, { "min-width", "min-size", false },
        { "min-height", "min-size", false }, { "min-block-size", "min-size", true }, { "min-inline-size", "min-size", true },
        { "max-width", "max-size", false }, { "max-height", "max-size", false }, { "max-block-size", "max-size", true },
        { "max-inline-size", "max-size", true }, { "overflow-x", "overflow", false }, { "overflow-y", "overflow", false },
        { "overflow-block", "overflow", true }, { "overflow-inline", "overflow", true },
        { "overscroll-behavior-x", "overscroll-behavior", false }, { "overscroll-behavior-y", "overscroll-behavior", false },
        { "overscroll-behavior-block", "overscroll-behavior", true }, { "overscroll-behavior-inline", "overscroll-behavior", true },
        { "contain-intrinsic-width", "contain-intrinsic-size", false }, { "contain-intrinsic-height", "contain-intrinsic-size", false },
        { "contain-intrinsic-block-size", "contain-intrinsic-size", true },
        { "contain-intrinsic-inline-size", "contain-intrinsic-size", true } };
    for (auto const& [property, group, by_flow] : others) {
        if (name == property)
            return LogicalGroup { std::string(group), by_flow };
    }
    return std::nullopt;
}

// Whether two properties say the same thing the two different ways.
bool crosses(std::string_view a, std::string_view b)
{
    std::optional<LogicalGroup> const first = logical_group(a);
    if (!first)
        return false;
    std::optional<LogicalGroup> const second = logical_group(b);
    return second && first->group == second->group && first->by_flow != second->by_flow;
}

// Takes out of a list every word on the properties `targets` names; a
// shorthand that says other things too is split, the others staying where
// it stood, each written by itself. Where the first of them stood: the
// place a declaration set in their stead goes, the end of the list when a
// shorthand that cannot be split (it waits on a var()) still speaks of them
// after it.
std::size_t take_out(std::vector<css::Declaration>& declarations, std::vector<std::string_view> const& targets, bool& changed)
{
    auto const is_target = [&](std::string_view name) { return std::find(targets.begin(), targets.end(), name) != targets.end(); };
    std::vector<css::Declaration> kept;
    constexpr std::size_t nowhere = static_cast<std::size_t>(-1);
    std::size_t place = nowhere;
    bool stuck = false;
    for (css::Declaration& declaration : declarations) {
        if (is_target(declaration.name)) {
            if (place == nowhere)
                place = kept.size();
            changed = true;
            continue;
        }
        std::vector<std::string_view> const* const names = longhand_names(declaration.name);
        if (!names || std::none_of(names->begin(), names->end(), is_target)) {
            kept.push_back(std::move(declaration));
            continue;
        }
        if (std::all_of(names->begin(), names->end(), is_target)) {
            if (place == nowhere)
                place = kept.size();
            changed = true;
            continue;
        }
        std::optional<std::vector<css::Declaration>> const parts = longhands_of(declaration);
        if (!parts || std::any_of(parts->begin(), parts->end(), [](css::Declaration const& part) { return part.value.empty(); })) {
            kept.push_back(std::move(declaration));
            stuck = true;
            continue;
        }
        for (css::Declaration const& part : *parts) {
            if (!is_target(part.name))
                kept.push_back(part);
            else if (place == nowhere)
                place = kept.size();
        }
        changed = true;
    }
    declarations = std::move(kept);
    return place == nowhere || stuck ? declarations.size() : place;
}

// Sets or removes one declaration of a list; whether the list changed.
bool edit_declaration(std::vector<css::Declaration>& declarations, std::string const& name, std::string const& value, bool important)
{
    std::string const lower = declaration_key(name);
    if (std::optional<bool> const legacy = edit_legacy_break(declarations, lower, value, important))
        return *legacy;
    std::vector<std::string_view> const own { lower };
    std::vector<std::string_view> const* const names = longhand_names(lower);
    std::vector<std::string_view> const& targets = names ? *names : own;
    if (value.empty()) {
        // Removed: the property, or every longhand of the shorthand.
        bool changed = false;
        take_out(declarations, targets, changed);
        if (names) {
            // The shorthand's own declaration, where it could not be split.
            std::size_t const before = declarations.size();
            std::erase_if(declarations, [&lower](css::Declaration const& d) { return d.name == lower; });
            changed = changed || declarations.size() != before;
        }
        return changed;
    }
    std::vector<css::Declaration> parsed = css::parse_declaration_list(lower + ": " + value);
    // Not one valid value of this property: ignored, as the CSSOM says
    // (§6.7.3 "set a CSS declaration": the value is parsed as the
    // property's grammar, and a failure changes nothing).
    if (parsed.size() != 1 || parsed.front().name != lower || parsed.front().important
        || !css::declaration_is_supported(parsed.front().name, parsed.front().value))
        return false;
    parsed.front().important = important;
    // In the place of what it replaces, else at the end. A shorthand is
    // kept as it was set: the cascade reads it, and the object model reads
    // its longhands out of it.
    bool changed = false;
    std::size_t place = take_out(declarations, targets, changed);
    // After everything that says the same the other way (by the flow of the
    // text for a side, by the sides for a flow), so that it has the last
    // word on it (CSSOM §6.6.1, "set a CSS declaration").
    for (std::size_t i = place; i < declarations.size(); ++i) {
        std::vector<std::string_view> const said { declarations[i].name };
        std::vector<std::string_view> const* const parts = longhand_names(declarations[i].name);
        bool crossed = false;
        for (std::string_view const part : parts ? *parts : said) {
            for (std::string_view const target : targets)
                crossed = crossed || crosses(part, target);
        }
        if (crossed)
            place = declarations.size();
    }
    if (names) {
        for (std::size_t i = declarations.size(); i-- > 0;) {
            if (declarations[i].name != lower)
                continue;
            declarations.erase(declarations.begin() + static_cast<std::ptrdiff_t>(i));
            if (i < place)
                --place;
        }
    }
    declarations.insert(declarations.begin() + static_cast<std::ptrdiff_t>(std::min(place, declarations.size())), std::move(parsed.front()));
    return true;
}

// The declarations a CSSStyleDeclaration that is not a computed style
// reads: its rule's, or its element's style attribute.
std::vector<css::Declaration> declarations_of(StyleDeclarationObject const& style)
{
    if (style.store)
        return style.store->read();
    dom::Element const* const element = style.element();
    return element ? declarations_of(*element) : std::vector<css::Declaration> {};
}

void write_declarations(Realm::Internals& in, StyleDeclarationObject& style, std::vector<css::Declaration> const& declarations)
{
    if (style.position_try) {
        // css-anchor-position-1 §4.3: the accepted properties, none !important.
        std::vector<css::Declaration> kept;
        for (css::Declaration const& declaration : declarations) {
            if (!declaration.important && css::position_try_property(declaration.name))
                kept.push_back(declaration);
        }
        style.store->write(kept);
        return;
    }
    if (style.store)
        style.store->write(declarations);
    else if (dom::Element* const element = style.element())
        write_declarations(in, *element, declarations);
}

// Sets or removes one declaration of a style attribute or a rule.
void set_declaration(Realm::Internals& in, StyleDeclarationObject& style, std::string const& name, std::string const& value, bool important)
{
    std::vector<css::Declaration> declarations = declarations_of(style);
    if (edit_declaration(declarations, name, value, important))
        write_declarations(in, style, declarations);
}

// The shorthands that share their values out plainly — one to four sides, or
// a start and an end — by their parts in the order written.
std::optional<std::vector<std::string>> shorthand_parts(std::string const& name)
{
    for (std::string_view const box : { "margin", "padding", "scroll-margin", "scroll-padding" }) {
        if (!name.starts_with(box))
            continue;
        std::string const own(box);
        if (name == own)
            return std::vector { own + "-top", own + "-right", own + "-bottom", own + "-left" };
        if (name == own + "-block" || name == own + "-inline")
            return std::vector { name + "-start", name + "-end" };
    }
    if (name == "inset")
        return std::vector<std::string> { "top", "right", "bottom", "left" };
    if (name == "inset-block" || name == "inset-inline")
        return std::vector { name + "-start", name + "-end" };
    if (name == "border-width" || name == "border-style" || name == "border-color") {
        std::string const part = name.substr(6);
        return std::vector { "border-top" + part, "border-right" + part, "border-bottom" + part, "border-left" + part };
    }
    if (name == "overflow" || name == "overscroll-behavior")
        return std::vector { name + "-x", name + "-y" };
    if (name == "gap")
        return std::vector<std::string> { "row-gap", "column-gap" };
    if (name == "place-content")
        return std::vector<std::string> { "align-content", "justify-content" };
    if (name == "place-items")
        return std::vector<std::string> { "align-items", "justify-items" };
    if (name == "place-self")
        return std::vector<std::string> { "align-self", "justify-self" };
    return std::nullopt;
}

// A declaration's component values without the white space between them.
std::vector<css::ComponentValue const*> significant_values(css::Declaration const& declaration)
{
    std::vector<css::ComponentValue const*> values;
    for (css::ComponentValue const& value : declaration.value) {
        if (!value.is_token(css::Token::Type::Whitespace))
            values.push_back(&value);
    }
    return values;
}

std::string length_text(css::LengthPercent const& length);
std::string animation_property_text(css::ComputedStyle const& style, std::string const& name);
std::string sides_text(std::string const& top, std::string const& right, std::string const& bottom, std::string const& left);
std::optional<std::string> part_of_shorthand(css::Declaration const& declaration, std::string const& part);

// The computed text of the properties of inline layout (css-inline-3):
// the text-box family, and vertical-align with its three longhands and
// dominant-baseline. `written_shift`, when given, stands for the length of
// a baseline-shift: a specified value keeps its length as it was written.
bool is_inline_layout_property(std::string_view name)
{
    return name == "text-box-trim" || name == "text-box-edge" || name == "line-fit-edge" || name == "text-box"
        || name == "vertical-align" || name == "alignment-baseline" || name == "baseline-shift" || name == "baseline-source"
        || name == "dominant-baseline" || name == "initial-letter";
}

std::string inline_layout_text(css::ComputedStyle const& style, std::string const& name, std::string const* written_shift = nullptr)
{
    if (name == "text-box-trim" || name == "text-box-edge" || name == "line-fit-edge" || name == "text-box") {
    static constexpr std::string_view trims[] = { "none", "trim-start", "trim-end", "trim-both" };
    static constexpr std::string_view overs[] = { "text", "cap", "ex", "ideographic", "ideographic-ink" };
    static constexpr std::string_view unders[] = { "text", "alphabetic", "ideographic", "ideographic-ink" };
    // A <text-edge> in its shortest form: one keyword where the other
    // is what that keyword alone means.
    auto const edge_text = [](css::TextEdge const& edge, std::string_view automatic) {
        if (edge.automatic)
            return std::string(automatic);
        std::string_view const over = overs[static_cast<std::size_t>(edge.over)];
        std::string_view const under = unders[static_cast<std::size_t>(edge.under)];
        if (over == under || (under == "text" && (over == "cap" || over == "ex")))
            return std::string(over);
        if (over == "text" && under == "alphabetic")
            return std::string(under);
        return std::string(over) + " " + std::string(under);
    };
    std::string const trim(trims[style.text_box_trim & 3]);
    if (name == "text-box-trim")
        return trim;
    if (name == "text-box-edge")
        return edge_text(style.text_box_edge, "auto");
    if (name == "line-fit-edge")
        return edge_text(style.line_fit_edge, "leading");
    if (style.text_box_edge.automatic)
        return style.text_box_trim == 0 ? "normal" : trim;
    std::string const edge = edge_text(style.text_box_edge, "auto");
    return style.text_box_trim == 3 ? edge : trim + " " + edge;
    }
    if (name == "initial-letter") {
        css::InitialLetter const& letter = style.initial_letter;
        if (letter.size < 1)
            return "normal";
        // The size in six significant digits, as a number is written.
        char digits[32];
        std::snprintf(digits, sizeof digits, "%.6g", static_cast<double>(letter.size));
        std::string out = digits;
        switch (letter.sink) {
        case css::InitialLetter::Sink::Omitted: break;
        case css::InitialLetter::Sink::Drop: out += " drop"; break;
        case css::InitialLetter::Sink::Raise: out += " raise"; break;
        case css::InitialLetter::Sink::Lines: out += " " + std::to_string(letter.lines); break;
        }
        return out;
    }
    static constexpr std::string_view metrics[] = { "baseline", "text-bottom", "alphabetic", "ideographic", "middle", "central",
        "mathematical", "hanging", "text-top" };
    if (name == "dominant-baseline")
        return style.dominant_baseline == css::BaselineMetric::Baseline ? "auto"
                                                                         : std::string(metrics[static_cast<std::size_t>(style.dominant_baseline)]);
    css::VerticalAlign const& align = style.vertical_align;
    std::string const alignment(metrics[static_cast<std::size_t>(align.alignment)]);
    std::string const source = align.source == css::VerticalAlign::Source::First ? "first"
        : align.source == css::VerticalAlign::Source::Last                         ? "last"
                                                                                   : "auto";
    std::string shift;
    switch (align.shift) {
    case css::VerticalAlign::Shift::Length: shift = written_shift ? *written_shift : length_text(align.offset); break;
    case css::VerticalAlign::Shift::Sub: shift = "sub"; break;
    case css::VerticalAlign::Shift::Super: shift = "super"; break;
    case css::VerticalAlign::Shift::Top: shift = "top"; break;
    case css::VerticalAlign::Shift::Center: shift = "center"; break;
    case css::VerticalAlign::Shift::Bottom: shift = "bottom"; break;
    }
    if (name == "alignment-baseline")
        return alignment;
    if (name == "baseline-shift")
        return shift;
    if (name == "baseline-source")
        return source;
    // The shorthand: each part that is not its initial value, in the
    // grammar's order; `baseline` when every one is.
    std::string out;
    auto const add = [&out](std::string const& part) { out += (out.empty() ? "" : " ") + part; };
    if (source != "auto")
        add(source);
    if (alignment != "baseline")
        add(alignment);
    bool const unmoved = align.shift == css::VerticalAlign::Shift::Length && align.offset.kind == css::LengthPercent::Kind::Px
        && align.offset.value == 0;
    if (!unmoved)
        add(shift);
    return out.empty() ? "baseline" : out;
}

// The same of a declaration as it was specified: its keywords in their
// canonical order and shortest form, a length as written.
std::string inline_layout_specified(css::Declaration const& declaration, std::string const& name)
{
    auto const waits = [](auto const& self, std::vector<css::ComponentValue> const& values) -> bool {
        return std::any_of(values.begin(), values.end(), [&](css::ComponentValue const& value) {
            if (value.is_function())
                return ascii_ci_equals(value.function().name, "var") || self(self, value.function().values);
            return value.is_block() && self(self, value.block().values);
        });
    };
    if (waits(waits, declaration.value))
        return name == declaration.name ? value_text(declaration) : std::string();
    // An initial letter's numbers stay as written where one is calculated.
    if (name == "initial-letter"
        && std::any_of(declaration.value.begin(), declaration.value.end(), [](css::ComponentValue const& value) { return value.is_function(); }))
        return value_text(declaration);
    css::ComputedStyle style;
    css::apply_declaration_alone(style, declaration);
    if (name == "initial-letter")
        return inline_layout_text(style, name);
    std::string written;
    for (css::ComponentValue const& value : declaration.value) {
        if (value.is_token(css::Token::Type::Whitespace) || value.is_token(css::Token::Type::Ident))
            continue;
        serialize_values({ value }, written);
        if (value.is_token(css::Token::Type::Number))
            written += "px"; // only a zero is a length without a unit
    }
    return inline_layout_text(style, name, written.empty() ? nullptr : &written);
}

std::string underline_position_text(std::uint8_t p)
{
    using namespace css;
    std::string out = (p & UnderlinePosition::FromFont) ? "from-font" : (p & UnderlinePosition::Under) ? "under" : "";
    if (p & (UnderlinePosition::Left | UnderlinePosition::Right))
        out += (out.empty() ? "" : " ") + std::string((p & UnderlinePosition::Left) ? "left" : "right");
    return out.empty() ? "auto" : out;
}

// A declaration of one of css/OverflowStyle.h's properties in its canonical
// form: the parts in their order, the ones that go without saying left out.
// Nullopt for another property, and for a value this does not settle.
std::optional<std::string> overflow_specified(css::Declaration const& declaration, std::string const& name)
{
    using Type = css::Token::Type;
    std::vector<css::ComponentValue const*> const values = significant_values(declaration);
    if (name.starts_with("overflow-clip-margin")) {
        // <visual-box> || <length>: padding-box goes without saying beside a
        // length or alone, and so does a zero beside another box.
        std::string box;
        std::string offset;
        for (css::ComponentValue const* value : values) {
            std::string text;
            serialize_values({ *value }, text);
            if (value->is_token(Type::Ident)) {
                if (ascii_ci_equals(text, "padding-box") || ascii_ci_equals(text, "border-box") || ascii_ci_equals(text, "content-box"))
                    box = ascii_lower(text);
                else
                    return std::nullopt; // a CSS-wide keyword
            } else if (value->is_token(Type::Number)) {
                offset = text + "px";
            } else {
                offset = text;
            }
        }
        if (box == "padding-box")
            box.clear();
        if (box.empty())
            return offset.empty() ? "0px" : offset;
        return offset.empty() || offset == "0px" ? box : box + " " + offset;
    }
    if (name != "text-overflow" && name != "block-ellipsis" && name != "max-lines" && name != "continue" && name != "line-clamp"
        && name != "-webkit-line-clamp" && name != "scroll-marker-group" && name != "scroll-target-group" && name != "scroll-axis-lock"
        && name != "scrollbar-gutter")
        return std::nullopt;
    for (css::ComponentValue const* value : values) {
        if (!value->is_token())
            return std::nullopt;
        if (!value->is_token(Type::Ident))
            continue;
        for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer" }) {
            if (ascii_ci_equals(value->token().value, wide))
                return std::string(wide);
        }
    }
    css::ComputedStyle style;
    css::apply_declaration_alone(style, declaration);
    return css::overflow_property_text(style, name, true, length_text);
}

// A declaration of one of the text decoration and ruby properties written
// in keywords: the words in their order, the ones that go without saying
// left out. text-decoration-inset says one length for two alike, and a
// text-shadow each shadow's color first.
std::optional<std::string> text_decor_specified(css::Declaration const& declaration, std::string const& name)
{
    using Type = css::Token::Type;
    std::vector<css::ComponentValue const*> const values = significant_values(declaration);
    if (name == "text-decoration-inset" || name == "text-shadow") {
        std::vector<std::vector<std::string>> parts(1);
        for (css::ComponentValue const* const value : values) {
            if (value->is_token(Type::Comma)) {
                parts.emplace_back();
                continue;
            }
            std::string text;
            serialize_values({ *value }, text);
            bool const length = value->is_token(Type::Dimension) || value->is_token(Type::Number)
                || (value->is_function() && css::is_math_function(value->function().name));
            if (name == "text-shadow" && !length)
                parts.back().insert(parts.back().begin(), std::move(text));
            else
                parts.back().push_back(std::move(text));
        }
        if (name == "text-decoration-inset" && parts[0].size() == 2 && parts[0][0] == parts[0][1])
            parts[0].pop_back();
        std::string out;
        for (std::vector<std::string> const& part : parts) {
            out += out.empty() ? "" : ", ";
            for (std::size_t i = 0; i < part.size(); ++i)
                out += (i ? " " : "") + part[i];
        }
        return out;
    }
    if (name != "text-emphasis-style" && name != "text-emphasis-position" && name != "text-decoration-skip-spaces" && !name.starts_with("ruby-")
        && name != "text-underline-position")
        return std::nullopt;
    for (css::ComponentValue const* const value : values) {
        if (!value->is_token())
            return std::nullopt;
        if (!value->is_token(Type::Ident))
            continue;
        for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer", "revert-rule" }) {
            if (ascii_ci_equals(value->token().value, wide))
                return std::string(wide);
        }
    }
    css::ComputedStyle style;
    css::apply_declaration_alone(style, declaration);
    if (name == "text-underline-position")
        return underline_position_text(style.text_underline_position);
    return css::text_decor_property_text(style, name, true, length_text);
}

bool waits_on_var(std::vector<css::ComponentValue> const& values)
{
    return std::any_of(values.begin(), values.end(), [](css::ComponentValue const& value) {
        if (value.is_function())
            return ascii_ci_equals(value.function().name, "var") || waits_on_var(value.function().values);
        return value.is_block() && waits_on_var(value.block().values);
    });
}

// The properties every bare number of which is a length: a zero written
// without a unit is 0px in what they write back.
bool takes_only_lengths(std::string const& name)
{
    static std::unordered_set<std::string_view> const names = [] {
        std::unordered_set<std::string_view> made = { "top", "right", "bottom", "left", "inset", "inset-block", "inset-inline",
            "inset-block-start", "inset-block-end", "inset-inline-start", "inset-inline-end", "width", "height", "min-width", "min-height",
            "max-width", "max-height", "block-size", "inline-size", "min-block-size", "min-inline-size", "max-block-size",
            "max-inline-size", "margin", "margin-top", "margin-right", "margin-bottom", "margin-left", "margin-block", "margin-inline",
            "margin-block-start", "margin-block-end", "margin-inline-start", "margin-inline-end", "padding", "padding-top",
            "padding-right", "padding-bottom", "padding-left", "padding-block", "padding-inline", "padding-block-start",
            "padding-block-end", "padding-inline-start", "padding-inline-end", "border-width", "border-top-width", "border-right-width",
            "border-bottom-width", "border-left-width", "border-block-width", "border-inline-width", "border-block-start-width",
            "border-block-end-width", "border-inline-start-width", "border-inline-end-width", "border-radius", "border-top-left-radius",
            "border-top-right-radius", "border-bottom-right-radius", "border-bottom-left-radius", "border-start-start-radius",
            "border-start-end-radius", "border-end-start-radius", "border-end-end-radius", "border-spacing", "outline-width",
            "outline-offset", "column-width", "column-rule-width", "flex-basis", "text-indent", "letter-spacing", "word-spacing",
            "font-size", "text-decoration-thickness", "text-decoration-inset", "text-underline-offset", "-webkit-text-stroke-width", "shape-margin", "perspective",
            "background-position", "background-size", "mask-position", "mask-size", "object-position", "perspective-origin", "cx", "cy",
            "r", "rx", "ry", "x", "y" };
        return made;
    }();
    return names.contains(name);
}

// A specified value in its canonical form where that is what it computes to
// — keywords, px and percentages, for the properties of the modules whose
// values are kept in files of their own — and as written otherwise.
std::string specified_text(css::Declaration const& declaration)
{
    using Type = css::Token::Type;
    std::string const& name = declaration.name;
    struct Simplify {
        bool before = t_simplify_math;
        bool canonical_before = t_canonical;
        Simplify(bool on, bool canonical)
        {
            t_simplify_math = on;
            t_canonical = canonical;
        }
        ~Simplify()
        {
            t_simplify_math = before;
            t_canonical = canonical_before;
        }
    } const simplify(!name.starts_with("--"), !name.starts_with("--") && !waits_on_var(declaration.value));
    // A bare zero where only a length may stand is 0px (css-values-4 §6.2).
    if (takes_only_lengths(name)) {
        bool zero = false;
        for (css::ComponentValue const& value : declaration.value)
            zero = zero || (value.is_token(Type::Number) && value.token().numeric_value == 0);
        if (zero) {
            css::Declaration lengths = declaration;
            for (css::ComponentValue& value : lengths.value) {
                if (!value.is_token(Type::Number) || value.token().numeric_value != 0)
                    continue;
                css::Token px;
                px.type = Type::Dimension;
                px.unit = "px";
                value.value = std::move(px);
            }
            return specified_text(lengths);
        }
    }
    if (name == "text-decoration-line") {
        // Its lines in their order (css-text-decor-4 §2.1).
        std::vector<css::ComponentValue const*> const words = significant_values(declaration);
        std::string out;
        std::size_t known = 0;
        for (std::string_view const line : { "underline", "overline", "line-through", "blink", "spelling-error", "grammar-error" }) {
            for (css::ComponentValue const* const word : words) {
                if (word->is_token(Type::Ident) && ascii_ci_equals(word->token().value, line)) {
                    out += (out.empty() ? "" : " ") + std::string(line);
                    ++known;
                }
            }
        }
        if (known == words.size() && known > 1)
            return out;
    }
    if (name == "container-type") {
        // The size words first (css-conditional-5 §3.1, in the grammar's order).
        std::vector<css::ComponentValue const*> const words = significant_values(declaration);
        std::string out;
        std::size_t known = 0;
        for (std::string_view const type : { "size", "inline-size", "scroll-state", "anchored" }) {
            for (css::ComponentValue const* const word : words) {
                if (word->is_token(Type::Ident) && ascii_ci_equals(word->token().value, type)) {
                    out += (out.empty() ? "" : " ") + std::string(type);
                    ++known;
                }
            }
        }
        if (known == words.size() && known > 1)
            return out;
    }
    if (name == "border-image-slice" || name == "border-image-width" || name == "border-image-outset" || name == "border-image-repeat") {
        // As few values as say them all, a slice's `fill` last.
        std::vector<std::string> texts;
        bool fill = false;
        bool plain = true;
        for (css::ComponentValue const* const word : significant_values(declaration)) {
            if (word->is_token(Type::Ident) && ascii_ci_equals(word->token().value, "fill") && name == "border-image-slice") {
                fill = true;
                continue;
            }
            plain = plain && !(word->is_function() && ascii_ci_equals(word->function().name, "var"));
            std::string text;
            serialize_values({ *word }, text);
            texts.push_back(std::move(text));
        }
        std::size_t const n = texts.size();
        if (plain && name == "border-image-repeat" && n == 2)
            return texts[0] == texts[1] ? texts[0] : texts[0] + " " + texts[1];
        if (plain && name != "border-image-repeat" && n >= 1 && n <= 4)
            return sides_text(texts[0], texts[n > 1 ? 1 : 0], texts[n > 2 ? 2 : 0], texts[n > 3 ? 3 : n > 1 ? 1 : 0]) + (fill ? " fill" : "");
    }
    if (name == "color-scheme") {
        // Its schemes in their order, `only` last wherever it was written
        // (css-color-adjust-1 §2).
        css::ComputedStyle style;
        css::apply_declaration_alone(style, declaration);
        if (style.color_scheme.written)
            return *style.color_scheme.written;
    }
    if (name == "overflow") {
        // One keyword where the two axes say the same.
        std::vector<css::ComponentValue const*> const axes = significant_values(declaration);
        if (axes.size() == 2 && axes[0]->is_token(Type::Ident) && axes[1]->is_token(Type::Ident)
            && ascii_ci_equals(axes[0]->token().value, axes[1]->token().value)) {
            std::string text;
            serialize_values({ *axes[0] }, text);
            return text;
        }
    }
    if (name == "shape-outside" || name == "clip-path" || name == "offset-path") {
        auto const one = [](css::ComponentValue const& value) {
            std::string out;
            serialize_values({ value }, out);
            return out;
        };
        if (std::optional<std::string> const text = basic_shape_value_text(declaration.value, one))
            return *text;
    }
    if (name == "object-position" || name == "background-image" || name == "mask-image" || name == "-webkit-mask-image"
        || name == "border-image-source" || name == "list-style-image" || name == "object-fit" || name == "content" || name == "cursor") {
        auto const one = [](css::ComponentValue const& value) {
            std::string out;
            serialize_values({ value }, out);
            return out;
        };
        bool waits = false;
        for (css::ComponentValue const& value : declaration.value)
            waits = waits || (value.is_function() && ascii_ci_equals(value.function().name, "var"));
        if (waits)
            return value_text(declaration);
        if (name == "object-fit") {
            // Its keywords in their order, `contain` unsaid beside scale-down.
            css::ComputedStyle style;
            style.object_fit = css::ObjectFit::CoverScaleDown;
            css::apply_declaration_alone(style, declaration);
            css::ComputedStyle other;
            css::apply_declaration_alone(other, declaration);
            if (style.object_fit != other.object_fit)
                return value_text(declaration);
            static constexpr std::string_view words[] = { "fill", "contain", "cover", "none", "scale-down", "cover scale-down" };
            return std::string(words[static_cast<std::size_t>(style.object_fit)]);
        }
        if (std::optional<std::string> const text
            = name == "object-position" ? position_value_text(declaration.value, one) : image_list_text(declaration.value, one))
            return *text;
        return value_text(declaration);
    }
    // A length that asks an anchor: as the length is written back, its
    // query in canonical order (css-anchor-position-1 §2.2).
    auto const asks_anchor = [](auto const& self, std::vector<css::ComponentValue> const& values) -> bool {
        return std::any_of(values.begin(), values.end(), [&](css::ComponentValue const& value) {
            if (value.is_block())
                return self(self, value.block().values);
            return value.is_function()
                && (ascii_ci_equals(value.function().name, "anchor") || ascii_ci_equals(value.function().name, "anchor-size") || self(self, value.function().values));
        });
    };
    if (declaration.value.size() <= 3) {
        for (css::ComponentValue const& value : declaration.value) {
            if (!value.is_token(css::Token::Type::Ident))
                continue;
            for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer" }) {
                if (ascii_ci_equals(value.token().value, wide))
                    return value_text(declaration);
            }
        }
    }
    if (is_inline_layout_property(name))
        return inline_layout_specified(declaration, name);
    // The alignment properties in their shortest form (css-align-3): no
    // `first`, `legacy` before its direction, a shorthand's one value where
    // both of its parts say the same.
    if (std::optional<css::AlignmentProperty> const property = css::alignment_property(name)) {
        std::optional<css::AlignmentWord> const word = css::parse_alignment(*property, significant_values(declaration));
        return word ? css::alignment_text(*word) : value_text(declaration);
    }
    if (auto const shorthand = css::place_shorthand(name)) {
        auto const words = css::parse_place(*shorthand, significant_values(declaration));
        return words ? css::place_text(words->first, words->second) : value_text(declaration);
    }
    // A gutter (css-align-3 §8): a zero is a length, and one value stands
    // for both where they are the same.
    if (name == "row-gap" || name == "column-gap" || name == "gap") {
        std::vector<css::ComponentValue const*> const values = significant_values(declaration);
        std::vector<std::string> texts;
        for (css::ComponentValue const* const value : values) {
            if (value->is_token(Type::Number) && value->token().numeric_value == 0) {
                texts.push_back("0px");
                continue;
            }
            std::string text;
            serialize_values({ *value }, text);
            texts.push_back(std::move(text));
        }
        if (texts.size() == 1 || (name == "gap" && texts.size() == 2 && texts[0] == texts[1]))
            return texts[0];
        if (name == "gap" && texts.size() == 2)
            return texts[0] + " " + texts[1];
        return value_text(declaration);
    }
    if (asks_anchor(asks_anchor, declaration.value)) {
        // A shorthand: each side as its longhand writes it.
        if (std::optional<std::vector<std::string>> const parts = shorthand_parts(name)) {
            std::vector<std::string> texts;
            for (std::string const& part : *parts) {
                std::optional<std::string> const text = part_of_shorthand(declaration, part);
                if (!text || text->empty())
                    return value_text(declaration);
                texts.push_back(*text);
            }
            if (texts.size() == 4)
                return sides_text(texts[0], texts[1], texts[2], texts[3]);
            if (texts.size() == 2)
                return texts[0] == texts[1] ? texts[0] : texts[0] + " " + texts[1];
            return value_text(declaration);
        }
        std::string physical = name;
        for (auto const& [logical, side] : { std::pair { "inset-block-start", "top" }, std::pair { "inset-block-end", "bottom" },
                 std::pair { "inset-inline-start", "left" }, std::pair { "inset-inline-end", "right" }, std::pair { "inline-size", "width" },
                 std::pair { "block-size", "height" }, std::pair { "min-inline-size", "min-width" }, std::pair { "min-block-size", "min-height" },
                 std::pair { "max-inline-size", "max-width" }, std::pair { "max-block-size", "max-height" },
                 std::pair { "margin-block-start", "margin-top" }, std::pair { "margin-block-end", "margin-bottom" },
                 std::pair { "margin-inline-start", "margin-left" }, std::pair { "margin-inline-end", "margin-right" } }) {
            if (name == logical)
                physical = side;
        }
        using L = css::LengthPercent css::ComputedStyle::*;
        static constexpr std::pair<std::string_view, L> fields[] = { { "top", &css::ComputedStyle::top }, { "right", &css::ComputedStyle::right },
            { "bottom", &css::ComputedStyle::bottom }, { "left", &css::ComputedStyle::left }, { "width", &css::ComputedStyle::width },
            { "height", &css::ComputedStyle::height }, { "min-width", &css::ComputedStyle::min_width }, { "min-height", &css::ComputedStyle::min_height },
            { "max-width", &css::ComputedStyle::max_width }, { "max-height", &css::ComputedStyle::max_height },
            { "margin-top", &css::ComputedStyle::margin_top }, { "margin-right", &css::ComputedStyle::margin_right },
            { "margin-bottom", &css::ComputedStyle::margin_bottom }, { "margin-left", &css::ComputedStyle::margin_left } };
        for (auto const& [field_name, field] : fields) {
            if (field_name != physical)
                continue;
            css::ComputedStyle style;
            css::LengthPercent const before = style.*field;
            css::Declaration one = declaration;
            one.name = physical;
            css::apply_declaration_alone(style, one);
            if (!(style.*field == before) || physical == "width")
                return length_text(style.*field);
        }
        return value_text(declaration);
    }
    if (name.starts_with("position-") || name.starts_with("anchor-")) {
        css::ComputedStyle style;
        css::apply_declaration_alone(style, declaration);
        if (std::optional<std::string> const text = css::anchor_property_text(style, name))
            return *text;
        return value_text(declaration);
    }
    if (name.starts_with("scroll-timeline") || name.starts_with("view-timeline") || name == "timeline-scope") {
        css::ComputedStyle style;
        css::apply_declaration_alone(style, declaration);
        return style.timelines || value_text(declaration) == "none" ? animation_property_text(style, name) : value_text(declaration);
    }
    // One timeline in its shortest form: scroll(block nearest) is scroll().
    // (A list is one per animation, which a declaration alone does not know.)
    if (name == "animation-timeline"
        && std::none_of(declaration.value.begin(), declaration.value.end(), [](css::ComponentValue const& v) { return v.is_token(Type::Comma); })) {
        css::ComputedStyle style;
        css::apply_declaration_alone(style, declaration);
        return style.animation ? animation_property_text(style, name) : value_text(declaration);
    }
    if (std::optional<std::string> const text = overflow_specified(declaration, name))
        return *text;
    if (std::optional<std::string> const text = text_decor_specified(declaration, name))
        return *text;
    if (!name.starts_with("scroll-") && !name.starts_with("overscroll-"))
        return value_text(declaration);
    for (css::ComponentValue const& value : declaration.value) {
        if (!value.is_token())
            return value_text(declaration);
        css::Token const& token = value.token();
        if (token.type == Type::Ident) {
            for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer" }) {
                if (ascii_ci_equals(token.value, wide))
                    return ascii_lower(token.value);
            }
        } else if (token.type == Type::Dimension && !ascii_ci_equals(token.unit, "px")) {
            return value_text(declaration);
        }
    }
    css::ComputedStyle style;
    css::apply_declaration_alone(style, declaration);
    auto const text = [&](std::string const& one) { return css::scroll_property_text(style, one, length_text).value_or(std::string()); };
    std::string physical = name;
    if (name.ends_with("-block") || name.ends_with("-inline")) {
        bool const block = name.ends_with("-block");
        std::string const stem = name.substr(0, name.size() - (block ? 6 : 7));
        if (stem == "overscroll-behavior")
            return text(stem + (block ? "-y" : "-x"));
        std::string const start = text(stem + (block ? "-top" : "-left"));
        std::string const end = text(stem + (block ? "-bottom" : "-right"));
        return start == end ? start : start + " " + end;
    }
    for (auto const& [logical, side] : { std::pair { "-block-start", "-top" }, std::pair { "-block-end", "-bottom" },
             std::pair { "-inline-start", "-left" }, std::pair { "-inline-end", "-right" } }) {
        if (name.ends_with(logical))
            physical = name.substr(0, name.size() - std::string_view(logical).size()) + side;
    }
    std::string const canonical = text(physical);
    return canonical.empty() ? value_text(declaration) : canonical;
}

// What a shorthand's declaration says of one of its parts; nullopt when
// `part` is not one of them.
std::optional<std::string> part_of_shorthand(css::Declaration const& declaration, std::string const& part)
{
    // position-try (css-anchor-position-1 §4.2): an order, then the fallbacks.
    if (declaration.name == "position-try" && (part == "position-try-order" || part == "position-try-fallbacks")) {
        std::string const whole = value_text(declaration);
        for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer" }) {
            if (ascii_ci_equals(whole, wide))
                return whole;
        }
        css::ComputedStyle style;
        css::apply_declaration_alone(style, declaration);
        return css::anchor_property_text(style, part);
    }
    // text-box and vertical-align (css-inline-3 §6.1, §4.2): each part as
    // the whole sets it.
    if ((declaration.name == "text-box" && (part == "text-box-trim" || part == "text-box-edge"))
        || (declaration.name == "vertical-align" && (part == "alignment-baseline" || part == "baseline-shift" || part == "baseline-source"))) {
        std::string const whole = value_text(declaration);
        for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer" }) {
            if (ascii_ci_equals(whole, wide))
                return whole;
        }
        return inline_layout_specified(declaration, part);
    }
    // line-clamp and overflow-clip-margin: each longhand as the whole sets it.
    if (declaration.name == "line-clamp" || declaration.name == "-webkit-line-clamp" || declaration.name == "overflow-clip-margin") {
        std::vector<std::string_view> const* const longhands = css::shorthand_longhands(declaration.name);
        if (!longhands || std::find(longhands->begin(), longhands->end(), part) == longhands->end())
            return std::nullopt;
        std::string const whole = value_text(declaration);
        for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer" }) {
            if (ascii_ci_equals(whole, wide))
                return whole;
        }
        if (declaration.name == "overflow-clip-margin")
            return specified_text(declaration);
        for (css::ComponentValue const& value : declaration.value) {
            if (value.is_function())
                return std::string(); // it waits on a substitution
        }
        css::ComputedStyle style;
        css::apply_declaration_alone(style, declaration);
        return css::overflow_property_text(style, part, true, length_text);
    }
    // The shorthands of timelines and animations: each part as the whole
    // computes it.
    if (declaration.name == "scroll-timeline" || declaration.name == "view-timeline" || declaration.name == "animation"
        || declaration.name == "animation-range") {
        std::vector<std::string_view> const* const longhands = css::shorthand_longhands(declaration.name);
        if (!longhands || std::find(longhands->begin(), longhands->end(), part) == longhands->end())
            return std::nullopt;
        std::string const whole = value_text(declaration);
        for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer" }) {
            if (ascii_ci_equals(whole, wide))
                return whole;
        }
        css::ComputedStyle style;
        css::apply_declaration_alone(style, declaration);
        if (!style.timelines && !style.animation)
            return std::nullopt;
        return animation_property_text(style, part);
    }
    std::optional<std::vector<std::string>> const parts = shorthand_parts(declaration.name);
    if (!parts)
        return std::nullopt;
    auto const found = std::find(parts->begin(), parts->end(), part);
    if (found == parts->end())
        return std::nullopt;
    // place-content, place-items and place-self: a part may be two words,
    // and the second part left out is not always the first again.
    if (auto const shorthand = css::place_shorthand(declaration.name)) {
        std::string const whole = value_text(declaration);
        for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer" }) {
            if (ascii_ci_equals(whole, wide))
                return whole;
        }
        for (css::ComponentValue const& value : declaration.value) {
            if (value.is_function() && ascii_ci_equals(value.function().name, "var"))
                return std::string();
        }
        auto const words = css::parse_place(*shorthand, significant_values(declaration));
        if (!words)
            return std::nullopt;
        return css::alignment_text(found == parts->begin() ? words->first : words->second);
    }
    std::vector<css::ComponentValue> values;
    for (css::ComponentValue const& value : declaration.value) {
        if (value.is_function() && ascii_ci_equals(value.function().name, "var"))
            return std::string(); // a pending substitution reads as nothing (css-variables-1 §3)
        if (!value.is_token(css::Token::Type::Whitespace))
            values.push_back(value);
    }
    if (values.empty() || values.size() > parts->size())
        return std::nullopt;
    std::size_t const i = static_cast<std::size_t>(found - parts->begin());
    std::size_t const pick = i < values.size() ? i : i == 3 && values.size() > 1 ? 1 : 0;
    css::Declaration one;
    one.name = part;
    one.value = { values[pick] };
    return specified_text(one);
}

// What a shorthand's declaration gives each of its longhands, each as a
// declaration of its own; nullopt for a declaration of a longhand, and for
// a shorthand that cannot be shared out. A longhand waiting on the
// shorthand's substitution has no value. The last ones are kept: a script
// that walks a sheet's rules asks about the same declarations over and over.
std::optional<std::vector<css::Declaration>> longhands_of(css::Declaration const& declaration)
{
    using Type = css::Token::Type;
    if (declaration.name == "all") {
        std::vector<css::ComponentValue const*> const words = significant_values(declaration);
        if (words.size() != 1 || !words[0]->is_token(Type::Ident))
            return std::nullopt;
        std::vector<css::Declaration> parts;
        for (std::string_view const name : all_longhands())
            parts.push_back({ std::string(name), { *words[0] }, declaration.important });
        return parts;
    }
    std::vector<std::string_view> const* const names = css::shorthand_longhands(declaration.name);
    if (!names)
        return std::nullopt;
    thread_local std::unordered_map<std::string, std::optional<std::vector<css::Declaration>>> kept;
    std::string key = declaration.name + (declaration.important ? "!" : ":") + value_text(declaration);
    if (auto const found = kept.find(key); found != kept.end())
        return found->second;
    if (kept.size() >= 2048)
        kept.clear();
    // The shorthands read a part at a time, then the rest.
    std::optional<std::vector<css::Declaration>> parts = std::vector<css::Declaration> {};
    for (std::string_view const name : *names) {
        std::optional<std::string> const text = part_of_shorthand(declaration, std::string(name));
        if (!text) {
            parts.reset();
            break;
        }
        css::Declaration part { std::string(name), {}, declaration.important };
        if (!text->empty()) {
            std::vector<css::Declaration> parsed = css::parse_declaration_list(part.name + ": " + *text);
            if (parsed.size() != 1) {
                parts.reset();
                break;
            }
            part.value = std::move(parsed.front().value);
        }
        parts->push_back(std::move(part));
    }
    if (!parts)
        parts = expand_shorthand(declaration);
    kept.emplace(std::move(key), parts);
    return parts;
}

// A declaration block as the object model holds it (CSSOM §6.6.1): one
// declaration a longhand or custom property, in the order they were last
// set. The block itself is kept as it was written, shorthands and all,
// since that is what the cascade reads; this is what a script sees of it.
struct HeldLonghand {
    std::string name;
    std::string text; // nothing while it waits on a var() in its shorthand
    bool important = false;
    bool pending = false;
    std::size_t source = 0; // the kept declaration that says it
};

struct HeldBlock {
    std::vector<HeldLonghand> longhands;
    std::unordered_map<std::string, std::size_t> places;
    std::vector<css::Declaration> sources; // the declarations as they are kept

    HeldLonghand const* find(std::string_view name) const
    {
        auto const found = places.find(std::string(name));
        return found == places.end() ? nullptr : &longhands[found->second];
    }
};

// A declaration's value as the block holds it: a CSS-wide keyword as
// itself whatever the property, anything else as the property writes it.
std::string held_text(css::Declaration const& declaration)
{
    if (!declaration.name.starts_with("--")) {
        std::vector<css::ComponentValue const*> const words = significant_values(declaration);
        if (words.size() == 1 && words[0]->is_token(css::Token::Type::Ident)) {
            for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer", "revert-rule" }) {
                if (ascii_ci_equals(words[0]->token().value, wide))
                    return std::string(wide);
            }
        }
    }
    return specified_text(declaration);
}

std::shared_ptr<HeldBlock const> held_block(std::vector<css::Declaration> const& declarations)
{
    struct Kept {
        std::string text;
        std::shared_ptr<HeldBlock const> block;
    };
    thread_local std::vector<Kept> kept;
    std::string const text = serialize_declarations(declarations);
    for (std::size_t i = 0; i < kept.size(); ++i) {
        if (kept[i].text == text) {
            if (i != 0)
                std::rotate(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(i), kept.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            return kept.front().block;
        }
    }
    // Set again, a property moves to the end; an important one is not
    // unseated by one that is not (css-cascade-5 §6.4).
    std::vector<HeldLonghand> all;
    std::unordered_map<std::string, std::size_t> last;
    auto const put = [&](HeldLonghand held) {
        if (auto const found = last.find(held.name); found != last.end()) {
            if (all[found->second].important && !held.important)
                return;
            all[found->second].name.clear();
        }
        last[held.name] = all.size();
        all.push_back(std::move(held));
    };
    for (std::size_t i = 0; i < declarations.size(); ++i) {
        css::Declaration const& declaration = declarations[i];
        if (std::optional<std::vector<css::Declaration>> const parts = longhands_of(declaration)) {
            for (css::Declaration const& part : *parts)
                put({ part.name, part.value.empty() ? std::string() : held_text(part), part.important, part.value.empty(), i });
        } else {
            put({ declaration.name, held_text(declaration), declaration.important, false, i });
        }
    }
    auto block = std::make_shared<HeldBlock>();
    block->sources = declarations;
    for (HeldLonghand& held : all) {
        if (held.name.empty())
            continue;
        block->places[held.name] = block->longhands.size();
        block->longhands.push_back(std::move(held));
    }
    if (kept.size() >= 32)
        kept.pop_back();
    kept.insert(kept.begin(), Kept { text, block });
    return block;
}

// A style object's block. A rule's is kept by the number its declarations
// were last read under, an element's by its style attribute's text: a
// script that walks a sheet, or reads one element's style property after
// property, pays for the block once.
std::shared_ptr<HeldBlock const> held_block_of(StyleDeclarationObject const& style)
{
    if (style.store) {
        std::uint64_t const stamp = style.store->stamp();
        if (stamp == 0)
            return held_block(style.store->read());
        thread_local std::vector<std::pair<std::uint64_t, std::shared_ptr<HeldBlock const>>> kept;
        for (std::size_t i = 0; i < kept.size(); ++i) {
            if (kept[i].first != stamp)
                continue;
            if (i != 0)
                std::rotate(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(i), kept.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            return kept.front().second;
        }
        std::shared_ptr<HeldBlock const> block = held_block(style.store->read());
        if (kept.size() >= 64)
            kept.pop_back();
        kept.insert(kept.begin(), { stamp, block });
        return block;
    }
    dom::Element const* const element = style.element();
    dom::Attr const* const attribute = element ? element->find_attribute("style") : nullptr;
    if (!attribute)
        return held_block({});
    thread_local std::vector<std::pair<std::string, std::shared_ptr<HeldBlock const>>> kept;
    for (std::size_t i = 0; i < kept.size(); ++i) {
        if (kept[i].first != attribute->value)
            continue;
        if (i != 0)
            std::rotate(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(i), kept.begin() + static_cast<std::ptrdiff_t>(i) + 1);
        return kept.front().second;
    }
    std::shared_ptr<HeldBlock const> block = held_block(valid_declarations(attribute->value));
    if (kept.size() >= 16)
        kept.pop_back();
    kept.insert(kept.begin(), { attribute->value, block });
    return block;
}

// The shorthands read a part at a time before the rest were shared out:
// each still writes its own value where it was written whole.
bool writes_its_own_value(std::string const& name)
{
    for (std::string_view const known : { "position-try", "text-box", "vertical-align", "line-clamp", "-webkit-line-clamp",
             "overflow-clip-margin", "scroll-timeline", "view-timeline", "animation", "animation-range" }) {
        if (name == known)
            return true;
    }
    return false;
}

// A shorthand's value as the block says it: every longhand of it held,
// with one importance, and a value of the shorthand that says them all.
// `important` is given whether they are.
std::optional<std::string> shorthand_value(HeldBlock const& block, std::string const& name, bool* important = nullptr,
    bool as_written = false)
{
    std::vector<css::Declaration> const& declarations = block.sources;
    std::vector<std::string_view> const* const names = longhand_names(name);
    if (!names || names->empty())
        return std::nullopt;
    // One that could not be shared out is held whole, under its own name.
    if (HeldLonghand const* const whole = block.find(name)) {
        if (important)
            *important = whole->important;
        return whole->text;
    }
    HeldLonghand const* const first = block.find(names->front());
    if (!first)
        return std::nullopt;
    bool one_source = true;
    bool pending = false;
    bool alike = true;
    for (std::string_view const longhand : *names) {
        HeldLonghand const* const held = block.find(longhand);
        if (!held || held->important != first->important)
            return std::nullopt;
        one_source = one_source && held->source == first->source;
        pending = pending || held->pending;
        alike = alike && held->text == first->text;
    }
    if (important)
        *important = first->important;
    css::Declaration const& source = declarations[first->source];
    bool const written_whole = one_source && source.name == name;
    // Where the declarations are kept, a shorthand is only ever the one
    // that was written: the cascade reads this text, and what it makes of a
    // shorthand put together here is not what it was given.
    if (as_written)
        return written_whole ? std::optional(value_text(source)) : std::nullopt;
    if (name == "all") {
        // Only a CSS-wide keyword is a value of `all`.
        for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer", "revert-rule" }) {
            if (alike && first->text == wide)
                return first->text;
        }
        return std::nullopt;
    }
    // Waiting on a substitution, it can only be written as it was.
    if (pending)
        return written_whole ? std::optional(value_text(source)) : std::nullopt;
    if (written_whole && writes_its_own_value(name))
        return specified_text(source);
    auto const text_of = [&](std::string_view longhand) {
        HeldLonghand const* const held = block.find(longhand);
        return held ? held->text : std::string();
    };
    if (std::optional<std::string> text = shorthand_text(name, text_of)) {
        // Said only when it reads back as the same longhands: a value that
        // lost something on the way is not the block's.
        std::vector<css::Declaration> parsed = css::parse_declaration_list(name + ": " + *text);
        std::optional<std::vector<css::Declaration>> const back
            = parsed.size() == 1 ? longhands_of(parsed.front()) : std::optional<std::vector<css::Declaration>> {};
        bool same = back.has_value();
        for (std::size_t i = 0; same && i < back->size(); ++i) {
            css::Declaration const& part = (*back)[i];
            same = !part.value.empty() && held_text(part) == text_of(part.name);
        }
        if (same)
            return text;
    }
    if (written_whole)
        return specified_text(source);
    return std::nullopt;
}

std::string block_text(std::vector<css::Declaration> const& declarations, bool kept)
{
    static std::unordered_set<std::string_view> const under_all(all_longhands().begin(), all_longhands().end());
    std::shared_ptr<HeldBlock const> const block = held_block(declarations);
    std::vector<bool> written(block->longhands.size(), false);
    std::vector<bool> source_written(declarations.size(), false);
    std::string out;
    auto const write = [&](std::string const& name, std::string const& text, bool important) {
        if (!out.empty())
            out += ' ';
        out += name + ": " + text;
        if (important)
            out += " !important";
        out += ';';
    };
    for (std::size_t at = 0; at < block->longhands.size(); ++at) {
        if (written[at])
            continue;
        HeldLonghand const& held = block->longhands[at];
        // A longhand waiting on its shorthand's var(): the shorthand as it
        // was written says it, once, where the first of them stands. What
        // was set over it since comes after it.
        if (held.pending) {
            written[at] = true;
            if (source_written[held.source])
                continue;
            source_written[held.source] = true;
            css::Declaration const& source = declarations[held.source];
            write(source.name, value_text(source), source.important);
            continue;
        }
        bool done = false;
        std::vector<std::string_view> candidates;
        if (block->longhands.size() >= all_longhands().size() && under_all.contains(held.name))
            candidates.push_back("all");
        std::vector<std::string_view> const& owners = shorthands_of(held.name);
        candidates.insert(candidates.end(), owners.begin(), owners.end());
        for (std::string_view const shorthand : candidates) {
            std::vector<std::string_view> const& names = *longhand_names(shorthand);
            bool free = true;
            for (std::string_view const longhand : names) {
                auto const found = block->places.find(std::string(longhand));
                free = free && found != block->places.end() && !written[found->second] && !block->longhands[found->second].pending;
            }
            if (!free)
                continue;
            // Not over a property between its longhands that says the same
            // the other way: the order they stand in is what decides.
            std::size_t first = block->longhands.size();
            std::size_t last = 0;
            for (std::string_view const longhand : names) {
                std::size_t const place = block->places.find(std::string(longhand))->second;
                first = std::min(first, place);
                last = std::max(last, place);
            }
            bool crossed = false;
            for (std::size_t between = first + 1; between < last && !crossed && last - first < 64; ++between) {
                std::string const& other = block->longhands[between].name;
                if (std::find(names.begin(), names.end(), other) != names.end() || !logical_group(other))
                    continue;
                for (std::string_view const longhand : names)
                    crossed = crossed || crosses(longhand, other);
            }
            if (crossed)
                continue;
            bool important = false;
            std::optional<std::string> const text = shorthand_value(*block, std::string(shorthand), &important, kept);
            if (!text || text->empty())
                continue;
            for (std::string_view const longhand : names)
                written[block->places.find(std::string(longhand))->second] = true;
            write(std::string(shorthand), *text, important);
            done = true;
            break;
        }
        if (done)
            continue;
        written[at] = true;
        css::Declaration const& source = declarations[held.source];
        write(held.name, kept && source.name == held.name ? value_text(source) : held.text, held.important);
    }
    return out;
}

std::string declaration_value(StyleDeclarationObject const& style, std::string const& name)
{
    std::string const lower = declaration_key(name);
    if (std::optional<std::string> const longhand = legacy_break_longhand(lower)) {
        // Written under its own name (in the style attribute's text), it
        // reads back as written.
        for (css::Declaration const& declaration : declarations_of(style)) {
            if (declaration.name == lower)
                return value_text(declaration);
        }
        std::string const value = declaration_value(style, *longhand);
        if (value == "page")
            return "always";
        if (value == "auto" || value == "avoid" || (lower != "page-break-inside" && (value == "left" || value == "right")))
            return value;
        return "";
    }
    std::shared_ptr<HeldBlock const> const block = held_block_of(style);
    if (longhand_names(lower))
        return shorthand_value(*block, lower).value_or(std::string());
    HeldLonghand const* const held = block->find(lower);
    return held ? held->text : std::string();
}

// Whether a property of the block is !important: a shorthand is when all
// of its longhands are.
bool declaration_important(StyleDeclarationObject const& style, std::string const& name)
{
    std::string const lower = declaration_key(name);
    std::shared_ptr<HeldBlock const> const block = held_block_of(style);
    std::vector<std::string_view> const own { lower };
    std::vector<std::string_view> const* const names = longhand_names(lower);
    if (HeldLonghand const* const whole = block->find(lower))
        return whole->important;
    for (std::string_view const longhand : names ? *names : own) {
        HeldLonghand const* const held = block->find(longhand);
        if (!held || !held->important)
            return false;
    }
    return true;
}


std::string px(float value)
{
    double const v = static_cast<double>(value);
    double const size = std::fabs(v);
    double scale = 1000;
    if (size >= 100)
        scale = size >= 100000 ? 1 : size >= 10000 ? 10 : size >= 1000 ? 100 : 1000;
    else if (size >= 10)
        scale = 10000;
    else if (size >= 1)
        scale = 100000;
    else if (size >= 0.001)
        scale = 1000000;
    return js::number_to_utf8(std::round(v * scale) / scale) + "px";
}

std::string color_text(Color const& color)
{
    if (color.a == 255)
        return "rgb(" + std::to_string(color.r) + ", " + std::to_string(color.g) + ", " + std::to_string(color.b) + ")";
    if (color.a == 0)
        return "rgba(0, 0, 0, 0)";
    // The alpha in the fewest decimals that come back to the same byte: two
    // when they do, else three (css-color-4 §15.2), so 128 reads 0.5.
    double const fraction = static_cast<double>(color.a) / 255;
    double alpha = std::round(fraction * 100) / 100;
    if (std::lround(alpha * 255) != color.a)
        alpha = std::round(fraction * 1000) / 1000;
    return "rgba(" + std::to_string(color.r) + ", " + std::to_string(color.g) + ", " + std::to_string(color.b) + ", "
        + js::number_to_utf8(alpha) + ")";
}

std::string length_text(css::LengthPercent const& length)
{
    switch (length.kind) {
    case css::LengthPercent::Kind::Auto: return "auto";
    case css::LengthPercent::Kind::Px: return px(length.value);
    case css::LengthPercent::Kind::Percent: return js::number_to_utf8(static_cast<double>(length.percent == 0 ? length.value : length.percent)) + "%";
    case css::LengthPercent::Kind::Math:
        return css::expression_text(length.expression, [](float v) { return px(v); },
            [](float v) { return js::number_to_utf8(static_cast<double>(v)); });
    case css::LengthPercent::Kind::Calc:
        return "calc(" + js::number_to_utf8(static_cast<double>(length.percent)) + (length.value < 0 ? "% - " + px(-length.value) : "% + " + px(length.value)) + ")";
    case css::LengthPercent::Kind::MinContent: return "min-content";
    case css::LengthPercent::Kind::MaxContent: return "max-content";
    case css::LengthPercent::Kind::FitContent: return "fit-content";
    }
    return "auto";
}

// An image as a computed value (css-images-3 §2): none, url("...") with the
// URL as resolved, or the gradient with its colors computed.
std::string image_text(css::BackgroundImage const& image)
{
    // A resolution in the digits a float keeps.
    auto const resolution_number = [](float value) {
        char text[32];
        std::snprintf(text, sizeof text, "%.7g", static_cast<double>(value));
        return std::string(text);
    };
    auto const quoted = [](std::string const& text) {
        std::string out = "\"";
        for (char const c : text) {
            if (c == '"' || c == '\\')
                out += '\\';
            out += c;
        }
        return out + "\"";
    };
    if (image.set) {
        // Every option as it was written, its resolution in dppx.
        std::string out = "image-set(";
        for (css::ImageSet::Option const& option : image.set->options) {
            if (out.back() != '(')
                out += ", ";
            out += (option.image.none() && !option.image.set ? std::string("url(\"\")") : image_text(option.image)) + " "
                + resolution_number(option.resolution) + "dppx";
            if (option.type)
                out += " type(" + quoted(*option.type) + ")";
        }
        return out + ")";
    }
    if (image.fade) {
        std::string out = "cross-fade(";
        for (css::CrossFade::Part const& part : image.fade->parts) {
            if (out.back() != '(')
                out += ", ";
            out += part.color ? color_text(part.image.gradient->stops.front().color) : image_text(part.image);
            if (part.percent)
                out += " " + js::number_to_utf8(static_cast<double>(*part.percent)) + "%";
        }
        return out + ")";
    }
    if (image.flat && image.gradient)
        return "image(" + color_text(image.gradient->stops.front().color) + ")";
    if (!image.url.empty()) {
        std::string out = "url(\"";
        for (char const c : image.url) {
            if (c == '"' || c == '\\')
                out += '\\';
            out += c;
        }
        return out + "\")";
    }
    if (!image.gradient)
        return "none";
    css::Gradient const& gradient = *image.gradient;
    using G = css::Gradient;
    std::string out = gradient.repeating ? "repeating-" : "";
    std::vector<std::string> parts;
    // The color interpolation method, after the direction or the shape.
    std::string method;
    if (gradient.method_said) {
        static constexpr std::string_view spaces[] = { "srgb", "srgb-linear", "display-p3", "a98-rgb", "prophoto-rgb", "rec2020",
            "xyz-d50", "xyz-d65", "lab", "lch", "oklab", "oklch", "hsl", "hwb" };
        static constexpr std::string_view hues[] = { "", " longer hue", " increasing hue", " decreasing hue" };
        method = "in " + std::string(spaces[gradient.interpolation_space]) + std::string(hues[gradient.hue_interpolation]);
    }
    if (gradient.kind == G::Kind::Linear) {
        out += "linear-gradient(";
        switch (gradient.corner) {
        case G::Corner::TopLeft: parts.push_back("to left top"); break;
        case G::Corner::TopRight: parts.push_back("to right top"); break;
        case G::Corner::BottomRight: parts.push_back("to right bottom"); break;
        case G::Corner::BottomLeft: parts.push_back("to left bottom"); break;
        case G::Corner::None:
            if (gradient.angle != 180)
                parts.push_back(js::number_to_utf8(static_cast<double>(gradient.angle)) + "deg");
            break;
        }
    } else if (gradient.kind == G::Kind::Conic) {
        out += "conic-gradient(";
        std::string head;
        if (gradient.angle != 0)
            head = "from " + js::number_to_utf8(static_cast<double>(gradient.angle)) + "deg";
        bool const centered = gradient.center_x.kind == css::LengthPercent::Kind::Percent && gradient.center_x.value == 50
            && gradient.center_y.kind == css::LengthPercent::Kind::Percent && gradient.center_y.value == 50;
        if (!centered)
            head += (head.empty() ? "at " : " at ") + length_text(gradient.center_x) + " " + length_text(gradient.center_y);
        if (!head.empty())
            parts.push_back(head);
    } else {
        out += "radial-gradient(";
        std::string shape;
        // A size written out says which shape it is.
        if (gradient.radius_x)
            shape = length_text(*gradient.radius_x) + (gradient.radius_y ? " " + length_text(*gradient.radius_y) : "");
        else if (gradient.shape == G::Shape::Circle)
            shape = "circle";
        switch (gradient.extent) {
        case G::Extent::FarthestCorner: break;
        case G::Extent::ClosestSide: shape += shape.empty() ? "closest-side" : " closest-side"; break;
        case G::Extent::ClosestCorner: shape += shape.empty() ? "closest-corner" : " closest-corner"; break;
        case G::Extent::FarthestSide: shape += shape.empty() ? "farthest-side" : " farthest-side"; break;
        }
        bool const centered = gradient.center_x.kind == css::LengthPercent::Kind::Percent && gradient.center_x.value == 50
            && gradient.center_y.kind == css::LengthPercent::Kind::Percent && gradient.center_y.value == 50;
        if (!centered)
            shape += (shape.empty() ? "at " : " at ") + length_text(gradient.center_x) + " " + length_text(gradient.center_y);
        if (!shape.empty())
            parts.push_back(shape);
    }
    if (!method.empty()) {
        if (parts.empty())
            parts.push_back(method);
        else
            parts.back() += " " + method;
    }
    for (std::size_t i = 0; i < gradient.stops.size() - (gradient.single_stop ? 1 : 0); ++i) {
        css::GradientStop const& stop = gradient.stops[i];
        if (stop.hint)
            parts.push_back(length_text(*stop.position));
        else
            parts.push_back(color_text(stop.color) + (stop.position ? " " + length_text(*stop.position) : ""));
    }
    for (std::size_t i = 0; i < parts.size(); ++i)
        out += (i ? ", " : "") + parts[i];
    return out + ")";
}

std::string repeat_text(css::BackgroundRepeatPair const& repeat)
{
    auto const one = [](css::BackgroundRepeat r) -> std::string {
        switch (r) {
        case css::BackgroundRepeat::Repeat: return "repeat";
        case css::BackgroundRepeat::Space: return "space";
        case css::BackgroundRepeat::Round: return "round";
        case css::BackgroundRepeat::NoRepeat: return "no-repeat";
        }
        return "repeat";
    };
    if (repeat.x == repeat.y)
        return one(repeat.x);
    if (repeat.x == css::BackgroundRepeat::Repeat && repeat.y == css::BackgroundRepeat::NoRepeat)
        return "repeat-x";
    if (repeat.x == css::BackgroundRepeat::NoRepeat && repeat.y == css::BackgroundRepeat::Repeat)
        return "repeat-y";
    return one(repeat.x) + " " + one(repeat.y);
}

std::string size_text(css::BackgroundSize const& size)
{
    switch (size.kind) {
    case css::BackgroundSize::Kind::Auto: return "auto";
    case css::BackgroundSize::Kind::Cover: return "cover";
    case css::BackgroundSize::Kind::Contain: return "contain";
    case css::BackgroundSize::Kind::Lengths:
        // Both sides, as the engines give a computed size.
        return length_text(size.width) + " " + length_text(size.height);
    }
    return "auto";
}

std::string box_text(css::BackgroundBox box)
{
    switch (box) {
    case css::BackgroundBox::BorderBox: return "border-box";
    case css::BackgroundBox::PaddingBox: return "padding-box";
    case css::BackgroundBox::ContentBox: return "content-box";
    case css::BackgroundBox::Text: return "text";
    }
    return "border-box";
}

std::string mask_box_text(css::MaskBox box)
{
    switch (box) {
    case css::MaskBox::BorderBox: return "border-box";
    case css::MaskBox::PaddingBox: return "padding-box";
    case css::MaskBox::ContentBox: return "content-box";
    case css::MaskBox::MarginBox: return "margin-box";
    case css::MaskBox::FillBox: return "fill-box";
    case css::MaskBox::StrokeBox: return "stroke-box";
    case css::MaskBox::ViewBox: return "view-box";
    case css::MaskBox::NoClip: return "no-clip";
    }
    return "border-box";
}

std::string mask_composite_text(css::MaskComposite op, bool webkit)
{
    using Op = css::MaskComposite;
    switch (op) {
    case Op::Add: return webkit ? "source-over" : "add";
    case Op::Subtract: return webkit ? "source-out" : "subtract";
    case Op::Intersect: return webkit ? "source-in" : "intersect";
    case Op::Exclude: return webkit ? "xor" : "exclude";
    case Op::Clear: return "clear";
    case Op::Copy: return "copy";
    case Op::SourceAtop: return "source-atop";
    case Op::DestinationOver: return "destination-over";
    case Op::DestinationIn: return "destination-in";
    case Op::DestinationOut: return "destination-out";
    case Op::DestinationAtop: return "destination-atop";
    case Op::PlusLighter: return "plus-lighter";
    }
    return "add";
}

// One of a layered property's lists as its computed value: a value for
// each image layer, the list repeated as far as there are layers
// (css-backgrounds-3 §2.2).
template<typename T, typename Text>
std::string layers_text(std::size_t layers, std::vector<T> const& list, T fallback, Text&& text)
{
    std::string out;
    for (std::size_t i = 0; i < std::max<std::size_t>(layers, 1); ++i) {
        if (i)
            out += ", ";
        out += text(list.empty() ? fallback : list[i % list.size()]);
    }
    return out;
}

std::string display_text(css::Display display)
{
    using D = css::Display;
    switch (display) {
    case D::Block: return "block";
    case D::Inline: return "inline";
    case D::ListItem: return "list-item";
    case D::FlowRoot: return "flow-root";
    case D::Flex: return "flex";
    case D::Grid: return "grid";
    case D::InlineBlock: return "inline-block";
    case D::InlineFlex: return "inline-flex";
    case D::InlineGrid: return "inline-grid";
    case D::Table: return "table";
    case D::InlineTable: return "inline-table";
    case D::TableRowGroup: return "table-row-group";
    case D::TableHeaderGroup: return "table-header-group";
    case D::TableFooterGroup: return "table-footer-group";
    case D::TableRow: return "table-row";
    case D::TableCell: return "table-cell";
    case D::TableCaption: return "table-caption";
    case D::TableColumnGroup: return "table-column-group";
    case D::TableColumn: return "table-column";
    case D::Contents: return "contents";
    case D::None: return "none";
    }
    return "none";
}

std::string border_style_text(css::BorderStyle style)
{
    switch (static_cast<int>(style)) {
    case 0: return "none";
    case 1: return "hidden";
    case 2: return "solid";
    case 3: return "dotted";
    case 4: return "dashed";
    case 5: return "double";
    case 6: return "groove";
    case 7: return "ridge";
    case 8: return "inset";
    case 9: return "outset";
    default: return "none";
    }
}

// --- Flex, grid and alignment as getComputedStyle writes them ---

std::string number_text(float value) { return js::number_to_utf8(static_cast<double>(value)); }

std::string breadth_text(css::TrackBreadth const& breadth)
{
    using K = css::TrackBreadth::Kind;
    switch (breadth.kind) {
    case K::Length: return length_text(breadth.length);
    case K::Flex: return number_text(breadth.fr) + "fr";
    case K::Auto: return "auto";
    case K::MinContent: return "min-content";
    case K::MaxContent: return "max-content";
    }
    return "auto";
}

// A track size as written (css-grid-1 §7.2): one breadth when the minimum
// and maximum are the same one, a flex factor alone over its auto minimum,
// fit-content() by its cap, minmax() otherwise.
std::string track_size_text(css::TrackSize const& size)
{
    if (size.fit_content)
        return "fit-content(" + length_text(*size.fit_content) + ")";
    std::string const min = breadth_text(size.min);
    std::string const max = breadth_text(size.max);
    if (min == max || (size.max.is_flexible() && size.min.kind == css::TrackBreadth::Kind::Auto))
        return max;
    return "minmax(" + min + ", " + max + ")";
}

std::string line_names_text(std::vector<std::string> const& names)
{
    if (names.empty())
        return {};
    std::string out = "[";
    for (std::size_t i = 0; i < names.size(); ++i)
        out += (i ? " " : "") + names[i];
    return out + "]";
}

std::string track_list_text(std::shared_ptr<css::GridTrackList const> const& list)
{
    if (!list || list->empty())
        return "none";
    std::string out;
    if (list->subgrid) {
        // An empty list of names is written out too: it holds a line's place.
        auto const names_text = [](std::vector<std::string> const& names) {
            return names.empty() ? std::string("[]") : line_names_text(names);
        };
        out = "subgrid";
        for (std::size_t i = 0; i <= list->subgrid_names.size(); ++i) {
            if (!list->subgrid_fill_names.empty() && list->subgrid_fill_at == i) {
                out += " repeat(auto-fill,";
                for (std::vector<std::string> const& names : list->subgrid_fill_names)
                    out += " " + names_text(names);
                out += ")";
            }
            if (i < list->subgrid_names.size())
                out += " " + names_text(list->subgrid_names[i]);
        }
        return out;
    }
    auto const add = [&](std::string const& part) {
        if (part.empty())
            return;
        if (!out.empty())
            out += ' ';
        out += part;
    };
    auto const add_repeat = [&] {
        std::string inner;
        auto const inner_add = [&](std::string const& part) {
            if (part.empty())
                return;
            if (!inner.empty())
                inner += ' ';
            inner += part;
        };
        inner_add(line_names_text(list->auto_repeat_leading_names));
        for (css::GridTrackList::Track const& track : list->auto_repeat_tracks) {
            inner_add(line_names_text(track.names));
            inner_add(track_size_text(track.size));
        }
        inner_add(line_names_text(list->auto_repeat_trailing_names));
        add(std::string("repeat(") + (list->auto_repeat == css::GridTrackList::AutoRepeat::Fit ? "auto-fit" : "auto-fill") + ", " + inner + ")");
    };
    for (std::size_t i = 0; i < list->tracks.size(); ++i) {
        if (list->auto_repeat != css::GridTrackList::AutoRepeat::None && list->auto_repeat_at == i)
            add_repeat();
        add(line_names_text(list->tracks[i].names));
        add(track_size_text(list->tracks[i].size));
    }
    if (list->auto_repeat != css::GridTrackList::AutoRepeat::None && list->auto_repeat_at >= list->tracks.size())
        add_repeat();
    add(line_names_text(list->trailing_names));
    return out;
}

std::string grid_line_text(css::GridLine const& line)
{
    using K = css::GridLine::Kind;
    switch (line.kind) {
    case K::Auto: return "auto";
    case K::Line: return std::to_string(line.number) + (line.name.empty() ? "" : " " + line.name);
    case K::Name: return line.name;
    case K::Span: return "span " + (line.number == 1 && !line.name.empty() ? line.name : std::to_string(line.number) + (line.name.empty() ? "" : " " + line.name));
    }
    return "auto";
}

// The grid-row, grid-column and grid-area shorthands (css-grid-1 §8.4): a
// later line is left out where the shorthand would have given it anyway —
// the earlier line's name when that is a name alone, else auto.
std::string grid_lines_text(std::vector<css::GridLine const*> lines)
{
    auto const implied = [](css::GridLine const& by, css::GridLine const& line) {
        if (by.kind == css::GridLine::Kind::Name)
            return line.kind == css::GridLine::Kind::Name && line.name == by.name;
        return line.is_auto();
    };
    // grid-area: column-end by column-start, row-end by row-start, then
    // column-start by row-start, each only once the ones after it are gone.
    std::size_t kept = lines.size();
    if (lines.size() == 4) {
        if (implied(*lines[1], *lines[3])) {
            kept = 3;
            if (implied(*lines[0], *lines[2])) {
                kept = 2;
                if (implied(*lines[0], *lines[1]))
                    kept = 1;
            }
        }
    } else if (lines.size() == 2 && implied(*lines[0], *lines[1])) {
        kept = 1;
    }
    std::string out;
    for (std::size_t i = 0; i < kept; ++i)
        out += (i ? " / " : "") + grid_line_text(*lines[i]);
    return out;
}

// grid-template-areas: one string per row, a cell no area covers a dot.
std::string grid_areas_text(std::shared_ptr<css::GridAreas const> const& areas)
{
    if (!areas || areas->rows <= 0 || areas->columns <= 0)
        return "none";
    std::vector<std::vector<std::string>> cells(static_cast<std::size_t>(areas->rows),
        std::vector<std::string>(static_cast<std::size_t>(areas->columns), "."));
    for (css::GridAreas::Area const& area : areas->areas) {
        for (int row = area.row_start; row < area.row_end && row <= areas->rows; ++row) {
            for (int column = area.column_start; column < area.column_end && column <= areas->columns; ++column)
                cells[static_cast<std::size_t>(row - 1)][static_cast<std::size_t>(column - 1)] = area.name;
        }
    }
    std::string out;
    for (std::vector<std::string> const& row : cells) {
        if (!out.empty())
            out += ' ';
        out += '"';
        for (std::size_t i = 0; i < row.size(); ++i)
            out += (i ? " " : "") + row[i];
        out += '"';
    }
    return out;
}

std::string grid_lanes_direction_text(css::GridLanesDirection const& direction)
{
    using Axis = css::GridLanesDirection::Axis;
    if (direction.axis == Axis::Normal)
        return "normal";
    std::string out = direction.axis == Axis::Row ? "row" : "column";
    if (direction.fill_reverse)
        out += " fill-reverse";
    if (direction.track_reverse)
        out += " track-reverse";
    return out;
}

// The grid-lanes shorthand: the lanes' names as one string, their tracks,
// then the direction; empty when the longhands say what it cannot (tracks
// or names in both axes, or across the lanes).
std::string grid_lanes_text(css::ComputedStyle const& style)
{
    bool const rows = style.grid_lanes_direction.axis == css::GridLanesDirection::Axis::Row;
    auto const& lanes = rows ? style.grid_template_rows : style.grid_template_columns;
    auto const& across = rows ? style.grid_template_columns : style.grid_template_rows;
    if (across)
        return "";
    std::string out;
    if (css::GridAreas const* const areas = style.grid_template_areas.get(); areas && areas->rows > 0) {
        if ((rows ? areas->columns : areas->rows) != 1)
            return "";
        int const count = rows ? areas->rows : areas->columns;
        std::vector<std::string> names(static_cast<std::size_t>(count), ".");
        for (css::GridAreas::Area const& area : areas->areas) {
            int const from = rows ? area.row_start : area.column_start;
            int const to = rows ? area.row_end : area.column_end;
            for (int i = from; i < to && i <= count; ++i)
                names[static_cast<std::size_t>(i - 1)] = area.name;
        }
        out += '"';
        for (std::size_t i = 0; i < names.size(); ++i)
            out += (i ? " " : "") + names[i];
        out += '"';
    }
    if (lanes)
        out += (out.empty() ? "" : " ") + track_list_text(lanes);
    if (out.empty() && style.grid_lanes_direction == css::GridLanesDirection { css::GridLanesDirection::Axis::Column })
        return "none";
    return out + (out.empty() ? "" : " ") + grid_lanes_direction_text(style.grid_lanes_direction);
}

std::string gap_text(css::LengthPercent const& gap, bool normal) { return normal ? "normal" : length_text(gap); }

// One value for a pair that says the same twice, as the shorthands serialize.
std::string pair_text(std::string const& first, std::string const& second)
{
    return first == second ? first : first + " " + second;
}

// The four sides' values as a box shorthand writes them: as few as say them all.
std::string sides_text(std::string const& top, std::string const& right, std::string const& bottom, std::string const& left)
{
    if (left != right)
        return top + " " + right + " " + bottom + " " + left;
    if (top != bottom)
        return top + " " + right + " " + bottom;
    if (top != right)
        return top + " " + right;
    return top;
}

// The custom properties an element sees, by name: its own over its base,
// an invalid one hiding the inherited one of the same name.
void custom_property_names(css::CustomProperties const& set, std::vector<std::string>& names)
{
    for (css::CustomProperties::Entry const& entry : set.entries) {
        if (entry->valid && std::find(names.begin(), names.end(), entry->name) == names.end())
            names.push_back(entry->name);
    }
    if (set.base)
        custom_property_names(*set.base, names);
}

std::string custom_property_text(css::ComputedStyle const& style, std::string const& name)
{
    if (!style.custom)
        return {};
    std::vector<css::ComponentValue> const* const value = style.custom->find(name);
    if (!value)
        return {};
    std::string out;
    serialize_values(*value, out);
    // The value without the whitespace around it (css-variables-1 §2.1).
    std::size_t const begin = out.find_first_not_of(" \t\n\r\f");
    if (begin == std::string::npos)
        return {};
    return out.substr(begin, out.find_last_not_of(" \t\n\r\f") - begin + 1);
}

// The computed value of one property as getComputedStyle spells it; empty
// for a property the engine does not compute.
// --- The animation-* and transition-* properties as getComputedStyle writes them ---

std::string seconds_text(double ms) { return css::serialize_css_number(ms / 1000) + "s"; }

// CSSOM §2.1 "serialize an identifier".
std::string identifier_text(std::string_view text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        unsigned char const c = static_cast<unsigned char>(text[i]);
        bool const digit = c >= '0' && c <= '9';
        if (c < 0x20 || c == 0x7f || (digit && (i == 0 || (i == 1 && text[0] == '-')))) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\%x ", static_cast<unsigned>(c));
            out += buffer;
        } else if (i == 0 && c == '-' && text.size() == 1) {
            out += "\\-";
        } else if (c >= 0x80 || c == '-' || c == '_' || digit || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            out += static_cast<char>(c);
        } else {
            out += '\\';
            out += static_cast<char>(c);
        }
    }
    return out;
}

// An animation name: an identifier, but a string for a name that would
// read back as a keyword.
std::string animation_name_text(std::optional<std::string> const& name)
{
    if (!name)
        return "none";
    for (std::string_view const reserved : { "none", "initial", "inherit", "unset", "revert", "revert-layer", "default" }) {
        if (ascii_ci_equals(*name, reserved)) {
            std::string out = "\"";
            for (char const c : *name) {
                if (c == '"' || c == '\\')
                    out += '\\';
                out += c;
            }
            return out + "\"";
        }
    }
    return identifier_text(*name);
}

std::string_view direction_text(css::PlaybackDirection direction)
{
    switch (direction) {
    case css::PlaybackDirection::Normal: return "normal";
    case css::PlaybackDirection::Reverse: return "reverse";
    case css::PlaybackDirection::Alternate: return "alternate";
    case css::PlaybackDirection::AlternateReverse: return "alternate-reverse";
    }
    return "normal";
}

std::string_view fill_text(css::FillMode fill)
{
    switch (fill) {
    case css::FillMode::Forwards: return "forwards";
    case css::FillMode::Backwards: return "backwards";
    case css::FillMode::Both: return "both";
    default: return "none";
    }
}

std::string_view composition_text(css::CompositeOperation operation)
{
    switch (operation) {
    case css::CompositeOperation::Add: return "add";
    case css::CompositeOperation::Accumulate: return "accumulate";
    default: return "replace";
    }
}

template<typename T, typename Text>
std::string list_text(std::vector<T> const& list, Text&& text)
{
    std::string out;
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (i)
            out += ", ";
        out += text(list[i]);
    }
    return out;
}

std::string count_text(double count) { return std::isinf(count) ? "infinite" : css::serialize_css_number(count); }

std::string animation_property_text(css::ComputedStyle const& style, std::string const& name)
{
    css::AnimationLists const animation = css::animation_lists_of(style.animation);
    css::TransitionLists const transition = style.transition ? *style.transition : css::TransitionLists {};
    auto const duration = [](std::optional<double> const& ms) { return seconds_text(ms.value_or(0)); };
    auto const easing = [](css::Easing const& e) { return e.serialize(); };
    if (name == "animation-name")
        return list_text(animation.names, animation_name_text);
    if (name == "animation-duration")
        return list_text(animation.durations, duration);
    if (name == "animation-timing-function")
        return list_text(animation.timing_functions, easing);
    if (name == "animation-delay")
        return list_text(animation.delays, seconds_text);
    if (name == "animation-iteration-count")
        return list_text(animation.iteration_counts, count_text);
    if (name == "animation-direction")
        return list_text(animation.directions, [](css::PlaybackDirection d) { return std::string(direction_text(d)); });
    if (name == "animation-fill-mode")
        return list_text(animation.fill_modes, [](css::FillMode f) { return std::string(fill_text(f)); });
    if (name == "animation-play-state")
        return list_text(animation.paused, [](bool paused) { return std::string(paused ? "paused" : "running"); });
    if (name == "animation-composition")
        return list_text(animation.compositions, [](css::CompositeOperation c) { return std::string(composition_text(c)); });
    if (name == "animation-timeline" || name.starts_with("animation-range")) {
        // One per animation-name, the lists repeated to meet them.
        auto const axis_text = [](css::TimelineRef::Axis axis) {
            return std::string(axis == css::TimelineRef::Axis::Inline ? "inline" : axis == css::TimelineRef::Axis::X ? "x" : axis == css::TimelineRef::Axis::Y ? "y" : "block");
        };
        auto const ref_text = [&](css::TimelineRef const& ref) -> std::string {
            switch (ref.kind) {
            case css::TimelineRef::Kind::Auto: return "auto";
            case css::TimelineRef::Kind::None: return "none";
            case css::TimelineRef::Kind::Named: return ref.name;
            case css::TimelineRef::Kind::Scroll: {
                std::string out = "scroll(";
                if (ref.scroller != css::TimelineRef::Scroller::Nearest)
                    out += ref.scroller == css::TimelineRef::Scroller::Root ? "root" : "self";
                if (ref.axis != css::TimelineRef::Axis::Block)
                    out += (out.back() == '(' ? "" : " ") + axis_text(ref.axis);
                return out + ")";
            }
            case css::TimelineRef::Kind::View: {
                std::string out = "view(";
                if (ref.axis != css::TimelineRef::Axis::Block)
                    out += axis_text(ref.axis);
                if (ref.inset_start || ref.inset_end) {
                    std::string const start = ref.inset_start ? length_text(*ref.inset_start) : "auto";
                    std::string const end = ref.inset_end ? length_text(*ref.inset_end) : "auto";
                    out += (out.back() == '(' ? "" : " ") + start + (end != start ? " " + end : "");
                }
                return out + ")";
            }
            }
            return "auto";
        };
        static constexpr char const* range_names[] = { "normal", "cover", "contain", "entry", "exit", "entry-crossing", "exit-crossing", "scroll" };
        auto const edge_text = [&](css::TimelineRange const& edge, float usual) -> std::string {
            bool const plain = edge.offset.kind == css::LengthPercent::Kind::Percent && edge.offset.value == usual;
            if (edge.name == css::TimelineRange::Name::Normal)
                return plain && usual == 0 ? "normal" : plain && usual == 100 ? "normal" : length_text(edge.offset);
            std::string const named = range_names[static_cast<std::size_t>(edge.name)];
            return plain ? named : named + " " + length_text(edge.offset);
        };
        std::string out;
        for (std::size_t i = 0; i < animation.names.size(); ++i) {
            if (i)
                out += ", ";
            auto const pick = [i](auto const& list) { return list[i % list.size()]; };
            if (name == "animation-timeline")
                out += ref_text(pick(animation.timelines));
            else if (name == "animation-range-start")
                out += edge_text(pick(animation.range_starts), 0);
            else if (name == "animation-range-end")
                out += edge_text(pick(animation.range_ends), 100);
            else {
                css::TimelineRange const start = pick(animation.range_starts);
                css::TimelineRange const end = pick(animation.range_ends);
                std::string const from = edge_text(start, 0);
                std::string const to = edge_text(end, 100);
                // A range name alone says both ends of it.
                bool const same_name = start.name == end.name && start.name != css::TimelineRange::Name::Normal
                    && start.offset == css::LengthPercent::percent_of(0) && end.offset == css::LengthPercent::percent_of(100);
                out += same_name ? std::string(range_names[static_cast<std::size_t>(start.name)]) : to == "normal" ? from : from + " " + to;
            }
        }
        return out;
    }
    if (name.starts_with("scroll-timeline") || name.starts_with("view-timeline") || name == "timeline-scope") {
        css::TimelineStyle const initial;
        css::TimelineStyle const& t = style.timelines ? *style.timelines : initial;
        auto const axis_text = [](css::TimelineRef::Axis axis) {
            return std::string(axis == css::TimelineRef::Axis::Inline ? "inline" : axis == css::TimelineRef::Axis::X ? "x" : axis == css::TimelineRef::Axis::Y ? "y" : "block");
        };
        auto const names = [](std::vector<std::string> const& list) {
            if (list.empty())
                return std::string("none");
            std::string out;
            for (std::string const& one : list)
                out += (out.empty() ? "" : ", ") + (one.empty() ? std::string("none") : one);
            return out;
        };
        if (name == "timeline-scope")
            return t.scope_all ? "all" : names(t.scope);
        bool const scroll = name.starts_with("scroll");
        std::vector<std::string> const& list = scroll ? t.scroll_names : t.view_names;
        std::vector<css::TimelineRef::Axis> const& axes = scroll ? t.scroll_axes : t.view_axes;
        if (name.ends_with("-name"))
            return names(list);
        std::size_t const count = std::max<std::size_t>(1, list.size());
        std::string out;
        for (std::size_t i = 0; i < count; ++i) {
            std::string one;
            css::TimelineRef::Axis const axis = axes[i % axes.size()];
            if (name.ends_with("-axis")) {
                one = axis_text(axis);
            } else if (name.ends_with("-inset")) {
                auto const& inset = t.view_insets[i % t.view_insets.size()];
                std::string const start = inset.first ? length_text(*inset.first) : "auto";
                std::string const end = inset.second ? length_text(*inset.second) : "auto";
                one = start == end ? start : start + " " + end;
            } else {
                one = i < list.size() && !list[i].empty() ? list[i] : "none";
                if (axis != css::TimelineRef::Axis::Block)
                    one += " " + axis_text(axis);
            }
            out += (i ? ", " : "") + one;
        }
        return out;
    }
    if (name == "animation") {
        // Each animation's parts in the shorthand's order, the initial ones
        // left out; nothing when a longhand's list does not match the
        // names' or holds what the shorthand cannot say.
        std::size_t const n = animation.names.size();
        if (animation.durations.size() != n || animation.timing_functions.size() != n || animation.delays.size() != n
            || animation.iteration_counts.size() != n || animation.directions.size() != n || animation.fill_modes.size() != n
            || animation.paused.size() != n || animation.compositions.size() != n)
            return "";
        std::string out;
        for (std::size_t i = 0; i < n; ++i) {
            if (animation.compositions[i] != css::CompositeOperation::Replace)
                return "";
            std::vector<std::string> parts;
            double const delay = animation.delays[i];
            if (animation.durations[i].value_or(0) != 0 || delay != 0)
                parts.push_back(duration(animation.durations[i]));
            if (!(animation.timing_functions[i] == css::Easing::ease()))
                parts.push_back(animation.timing_functions[i].serialize());
            if (delay != 0)
                parts.push_back(seconds_text(delay));
            if (animation.iteration_counts[i] != 1)
                parts.push_back(count_text(animation.iteration_counts[i]));
            if (animation.directions[i] != css::PlaybackDirection::Normal)
                parts.push_back(std::string(direction_text(animation.directions[i])));
            if (animation.fill_modes[i] != css::FillMode::None)
                parts.push_back(std::string(fill_text(animation.fill_modes[i])));
            if (animation.paused[i])
                parts.push_back("paused");
            if (animation.names[i] || parts.empty())
                parts.push_back(animation_name_text(animation.names[i]));
            if (i)
                out += ", ";
            for (std::size_t p = 0; p < parts.size(); ++p)
                out += (p ? " " : "") + parts[p];
        }
        return out;
    }
    if (name == "transition-property")
        return transition.properties.empty() ? "none" : list_text(transition.properties, identifier_text);
    if (name == "transition-duration")
        return list_text(transition.durations, seconds_text);
    if (name == "transition-timing-function")
        return list_text(transition.timing_functions, easing);
    if (name == "transition-delay")
        return list_text(transition.delays, seconds_text);
    if (name == "transition-behavior")
        return list_text(transition.allow_discrete, [](bool allow) { return std::string(allow ? "allow-discrete" : "normal"); });
    if (name == "transition") {
        std::size_t const n = std::max<std::size_t>(transition.properties.size(), 1);
        if (transition.durations.size() != n || transition.timing_functions.size() != n || transition.delays.size() != n
            || transition.allow_discrete.size() != n)
            return "";
        std::string out;
        for (std::size_t i = 0; i < n; ++i) {
            std::vector<std::string> parts;
            std::string const property = transition.properties.empty() ? "none" : identifier_text(transition.properties[i]);
            if (property != "all")
                parts.push_back(property);
            double const delay = transition.delays[i];
            if (transition.durations[i] != 0 || delay != 0)
                parts.push_back(seconds_text(transition.durations[i]));
            if (!(transition.timing_functions[i] == css::Easing::ease()))
                parts.push_back(transition.timing_functions[i].serialize());
            if (delay != 0)
                parts.push_back(seconds_text(delay));
            if (transition.allow_discrete[i])
                parts.push_back("allow-discrete");
            if (parts.empty())
                parts.push_back("all");
            if (i)
                out += ", ";
            for (std::size_t p = 0; p < parts.size(); ++p)
                out += (p ? " " : "") + parts[p];
        }
        return out;
    }
    return "";
}

// The content property as CSSOM serializes it: normal, none, or the items
// in order — strings quoted, attr() as the string it comes to on the
// originating element (css-values-5 §7.7), the quote keywords, counter()
// and counters() with the style left out when it is decimal — then a slash
// and the alternative text when there is one.
std::string content_text(css::Content const& content, dom::Element const& element)
{
    using css::ContentItem;
    if (content.kind == css::Content::Kind::Normal)
        return "normal";
    if (content.kind == css::Content::Kind::None)
        return "none";
    auto const items = [&element](std::vector<ContentItem> const& list) {
        std::string text;
        for (ContentItem const& item : list) {
            if (!text.empty())
                text += ' ';
            std::string const styled = item.style == css::ListStyleType::decimal() ? std::string() : ", " + item.style.css_text();
            switch (item.kind) {
            case ContentItem::Kind::String: text += css::css_string_text(item.text); break;
            case ContentItem::Kind::Attr:
                if (dom::Attr const* const attribute = element.find_attribute(item.text))
                    text += css::css_string_text(attribute->value);
                else
                    text += css::css_string_text(item.fallback);
                break;
            case ContentItem::Kind::OpenQuote: text += "open-quote"; break;
            case ContentItem::Kind::CloseQuote: text += "close-quote"; break;
            case ContentItem::Kind::NoOpenQuote: text += "no-open-quote"; break;
            case ContentItem::Kind::NoCloseQuote: text += "no-close-quote"; break;
            case ContentItem::Kind::Counter: text += "counter(" + item.text + styled + ")"; break;
            case ContentItem::Kind::Counters:
                text += "counters(" + item.text + ", " + css::css_string_text(item.fallback) + styled + ")";
                break;
            }
        }
        return text;
    };
    std::string text = items(content.items);
    if (content.alt)
        text += " / " + items(*content.alt);
    return text;
}

// Whether an inline element's width and height are its own: a picture's, a
// frame's or a control's, which are not text.
bool sized_inline(dom::Element const& element)
{
    static constexpr std::string_view sized[] = { "audio", "button", "canvas", "embed", "iframe", "img", "input", "meter", "object",
        "progress", "select", "textarea", "video" };
    return std::find(std::begin(sized), std::end(sized), element.local_name()) != std::end(sized);
}

// `resolved` false: the computed value alone, never what layout made of it.
// `pseudo` names the element's pseudo-element the style is of ("before"),
// whose own box is what layout made of it; empty for the element's.
std::string computed_property(Realm::Internals& in, dom::Element& element, css::ComputedStyle const& style, std::string const& name,
    bool resolved = true, std::string_view pseudo = {})
{
    using namespace css;
    // A vendor-prefixed alias answers as its standard property.
    if (std::optional<std::string_view> const standard = property_alias_of(name))
        return computed_property(in, element, style, std::string(*standard), resolved, pseudo);
    // The browser's own (css-position-4 §3.3): whether it is in the top layer.
    if (name == "overlay")
        return element.in_top_layer() && pseudo.empty() ? "auto" : "none";
    std::optional<LayoutBox> box;
    // An anchor function computes to what it came to where the box was put
    // (css-anchor-position-1 §2.2, §3.1): each of the lengths that may hold
    // one is read from the style with that written in.
    static constexpr std::string_view anchor_lengths[] = { "top", "right", "bottom", "left", "width", "height", "min-width", "max-width",
        "min-height", "max-height", "margin-top", "margin-right", "margin-bottom", "margin-left" };
    if (style.out_of_flow() && std::find(std::begin(anchor_lengths), std::end(anchor_lengths), name) != std::end(anchor_lengths)
        && css::style_reads_anchor(style)) {
        std::optional<LayoutBox> const own = pseudo.empty() ? (in.hooks.layout_box ? in.hooks.layout_box(element) : std::nullopt)
            : in.hooks.layout_pseudo_box                    ? in.hooks.layout_pseudo_box(element, pseudo)
                                                            : std::nullopt;
        css::ComputedStyle settled = style;
        css::AnchorSettled came_to;
        if (own && own->anchored && own->anchored->used) {
            came_to = *own->anchored->used;
            float const per = in.hooks.device_scale > 0 ? in.hooks.device_scale : 1.0f;
            for (float& value : came_to.px)
                value /= per;
        } else {
            came_to.asked = came_to.failed = 0x3fff;
        }
        css::write_settled(settled, came_to);
        return computed_property(in, element, settled, name, resolved, pseudo);
    }
    auto const box_of = [&]() -> std::optional<LayoutBox> {
        if (!box && resolved) {
            if (pseudo.empty() && in.hooks.layout_box)
                box = in.hooks.layout_box(element);
            else if (!pseudo.empty() && in.hooks.layout_pseudo_box)
                box = in.hooks.layout_pseudo_box(element, pseudo);
        }
        return box;
    };
    // Laying the page out may restyle it, which rewrites `style` in place and
    // frees what its pointers held: the properties that read the box have it
    // before anything is read from the style.
    if (name == "width" || name == "height" || name == "transform" || name == "-webkit-transform" || name == "top" || name == "right"
        || name == "bottom" || name == "left"
        || name.ends_with("transform-origin") || name.ends_with("perspective-origin"))
        box_of();
    if (name == "display") {
        if (style.grid_lanes)
            return style.display == css::Display::InlineGrid ? "inline-grid-lanes" : "grid-lanes";
        // The legacy flexible box reads as it was written while no clamp
        // makes a block container of it (css-overflow-4 §6.1.1).
        if (style.webkit_box && (style.display == css::Display::Flex || style.display == css::Display::InlineFlex))
            return style.display == css::Display::Flex ? "-webkit-box" : "-webkit-inline-box";
        if (style.ruby_role != css::RubyRole::None && (style.display == css::Display::Inline || style.display == css::Display::Block)) {
            static constexpr std::string_view words[] = { "", "ruby", "ruby-base", "ruby-text", "ruby-base-container", "ruby-text-container" };
            return (style.display == css::Display::Block ? "block " : "") + std::string(words[static_cast<std::size_t>(style.ruby_role)]);
        }
        return display_text(style.display);
    }
    if (name == "position") {
        switch (style.position) {
        case Position::Static: return "static";
        case Position::Relative: return "relative";
        case Position::Absolute: return "absolute";
        case Position::Fixed: return "fixed";
        case Position::Sticky: return "sticky";
        }
    }
    if (name == "visibility")
        return style.visibility == Visibility::Visible ? "visible" : "hidden";
    if (name == "opacity")
        return js::number_to_utf8(static_cast<double>(style.opacity));
    if (name == "float")
        return style.floating == Float::None ? "none" : style.floating == Float::Left ? "left" : "right";
    if (name == "clear") {
        switch (style.clear) {
        case Clear::None: return "none";
        case Clear::Left: return "left";
        case Clear::Right: return "right";
        case Clear::Both: return "both";
        }
    }
    auto const overflow_text = [](Overflow overflow) -> std::string {
        switch (overflow) {
        case Overflow::Visible: return "visible";
        case Overflow::Clip: return "clip";
        case Overflow::Hidden: return "hidden";
        case Overflow::Auto: return "auto";
        case Overflow::Scroll: return "scroll";
        }
        return "visible";
    };
    if (name == "overflow")
        return overflow_text(style.overflow_x) + (style.overflow_x == style.overflow_y ? "" : " " + overflow_text(style.overflow_y));
    if (name == "overflow-x")
        return overflow_text(style.overflow_x);
    if (name == "overflow-y")
        return overflow_text(style.overflow_y);
    if (name == "width" || name == "height") {
        // The used value, which is what the property sizes: the content box,
        // or the border box under box-sizing: border-box. The style's own
        // lengths are the engine's px; the box is CSS px. An inline box has
        // no use for either, and reads as it was written.
        bool const sizes = style.display != Display::Inline || !pseudo.empty() || !element.is_html() || sized_inline(element);
        if (std::optional<LayoutBox> const b = sizes ? box_of() : std::nullopt) {
            bool const wide = name == "width";
            float used = wide ? b->width : b->height;
            if (style.box_sizing != BoxSizing::BorderBox) {
                float const scale = in.hooks.device_scale > 0 ? in.hooks.device_scale : 1.0f;
                auto const fixed = [](LengthPercent const& length) {
                    return length.kind == LengthPercent::Kind::Px ? length.value : 0.0f;
                };
                float const edges = wide
                    ? style.border_left.width + style.border_right.width + fixed(style.padding_left) + fixed(style.padding_right)
                    : style.border_top.width + style.border_bottom.width + fixed(style.padding_top) + fixed(style.padding_bottom);
                used = std::max(0.0f, used - edges / scale);
            }
            return px(used);
        }
        return length_text(name == "width" ? style.width : style.height);
    }
    // An auto margin of a box in a position area is none at all.
    auto const open_margin = [&](LengthPercent const& margin, bool across) {
        if (!resolved || !margin.is_auto() || !style.out_of_flow() || !style.anchor)
            return false;
        std::optional<LayoutBox> const own = box_of();
        return own && own->anchored && (across ? own->anchored->open_across : own->anchored->open_down);
    };
    if (name == "min-width") return length_text(style.min_width);
    // A maximum that is no maximum is none (css-sizing-3 §5.2); the style
    // holds it as auto.
    if (name == "max-width") return style.max_width.kind == css::LengthPercent::Kind::Auto ? "none" : length_text(style.max_width);
    if (name == "min-height") return length_text(style.min_height);
    if (name == "max-height") return style.max_height.kind == css::LengthPercent::Kind::Auto ? "none" : length_text(style.max_height);
    if (name == "margin-top") return open_margin(style.margin_top, false) ? "0px" : length_text(style.margin_top);
    if (name == "margin-right") return open_margin(style.margin_right, true) ? "0px" : length_text(style.margin_right);
    if (name == "margin-bottom") return open_margin(style.margin_bottom, false) ? "0px" : length_text(style.margin_bottom);
    if (name == "margin-left") return open_margin(style.margin_left, true) ? "0px" : length_text(style.margin_left);
    if (name == "padding-top") return length_text(style.padding_top);
    if (name == "padding-right") return length_text(style.padding_right);
    if (name == "padding-bottom") return length_text(style.padding_bottom);
    if (name == "padding-left") return length_text(style.padding_left);
    if (name == "top" || name == "right" || name == "bottom" || name == "left") {
        int const side = name == "top" ? 0 : name == "right" ? 1 : name == "bottom" ? 2 : 3;
        LengthPercent const& inset = side == 0 ? style.top : side == 1 ? style.right : side == 2 ? style.bottom : style.left;
        // The used value (CSSOM §9): an auto inset of a box out of the flow
        // is how far it stands from its containing block; one of a box in a
        // position area, or along the axis it is centered on its anchor by,
        // is none at all (css-anchor-position-1 §3.1, §4.2).
        if (resolved && inset.is_auto() && style.out_of_flow() && in.hooks.layout_box && in.hooks.computed_style) {
            std::optional<LayoutBox> const own = box_of();
            if (own && own->anchored && (side == 1 || side == 3 ? own->anchored->open_across : own->anchored->open_down))
                return "0px";
            dom::Element const* holder = nullptr;
            css::ComputedStyle const* holder_style = nullptr;
            for (dom::Node* node = pseudo.empty() ? dom::flat_parent(element) : &element; node && node->is_element();
                 node = dom::flat_parent(*node)) {
                auto const& ancestor = static_cast<dom::Element const&>(*node);
                css::ComputedStyle const* const s = in.hooks.computed_style(ancestor);
                if (s && (style.position == Position::Fixed ? s->contains_fixed() : s->contains_absolute())) {
                    holder = &ancestor;
                    holder_style = s;
                    break;
                }
            }
            float const per = in.hooks.device_scale > 0 ? in.hooks.device_scale : 1.0f;
            float cb_x = 0;
            float cb_y = 0;
            float cb_w = in.hooks.viewport_width;
            float cb_h = in.hooks.viewport_height;
            if (holder) {
                std::optional<LayoutBox> const outer = in.hooks.layout_box(*holder);
                if (outer) {
                    cb_x = outer->x + holder_style->border_left.width / per;
                    cb_y = outer->y + holder_style->border_top.width / per;
                    cb_w = outer->width - (holder_style->border_left.width + holder_style->border_right.width) / per;
                    cb_h = outer->height - (holder_style->border_top.width + holder_style->border_bottom.width) / per;
                }
            } else if (in.hooks.scroll_position && style.position == Position::Fixed) {
                std::pair<int, int> const at = in.hooks.scroll_position(*in.document);
                cb_x = static_cast<float>(at.first);
                cb_y = static_cast<float>(at.second);
            }
            if (own) {
                auto const margin = [&](LengthPercent const& m) {
                    return m.is_auto() ? 0.0f : (m.kind == LengthPercent::Kind::Percent ? m.value * cb_w / 100 : m.value / per);
                };
                float const value = side == 0 ? own->y - margin(style.margin_top) - cb_y
                    : side == 1               ? cb_x + cb_w - (own->x + own->width + margin(style.margin_right))
                    : side == 2               ? cb_y + cb_h - (own->y + own->height + margin(style.margin_bottom))
                                              : own->x - margin(style.margin_left) - cb_x;
                return px(value);
            }
        }
        return length_text(inset);
    }
    if (name == "z-index")
        return style.z_index ? std::to_string(*style.z_index) : "auto";
    if (name == "box-sizing")
        return style.box_sizing == BoxSizing::BorderBox ? "border-box" : "content-box";
    if (name == "appearance" || name == "-webkit-appearance")
        return appearance_keywords[static_cast<std::size_t>(style.appearance)];
    if (name == "aspect-ratio") {
        if (style.aspect_ratio.ratio <= 0)
            return "auto";
        std::string const ratio = js::number_to_utf8(static_cast<double>(style.aspect_ratio.ratio)) + " / 1";
        return style.aspect_ratio.with_auto ? "auto " + ratio : ratio;
    }
    if (name == "object-fit") {
        switch (style.object_fit) {
        case ObjectFit::Fill: return "fill";
        case ObjectFit::Contain: return "contain";
        case ObjectFit::Cover: return "cover";
        case ObjectFit::None: return "none";
        case ObjectFit::ScaleDown: return "scale-down";
        case ObjectFit::CoverScaleDown: return "cover scale-down";
        }
    }
    if (name == "object-view-box")
        return style.object_view_box ? css::object_view_box_text(*style.object_view_box, length_text) : "none";
    if (name == "image-rendering") {
        static constexpr std::string_view words[] = { "auto", "smooth", "high-quality", "crisp-edges", "pixelated" };
        return std::string(words[static_cast<std::size_t>(style.image_rendering)]);
    }
    if (name == "image-orientation")
        return style.image_orientation_none ? "none" : "from-image";
    if (name == "image-resolution") {
        css::ComputedStyle::ImageResolution const& resolution = style.image_resolution;
        std::string out = resolution.from_image ? "from-image" : "";
        if (!resolution.from_image || resolution.dppx != 1)
            out += (out.empty() ? "" : " ") + js::number_to_utf8(static_cast<double>(resolution.dppx)) + "dppx";
        return resolution.snap ? out + " snap" : out;
    }
    if (name == "object-position")
        return length_text(style.object_position_x) + " " + length_text(style.object_position_y);
    if (name == "color")
        return color_text(style.color);
    if (name == "background-color")
        return color_text(style.background_color);
    if (name == "font-size")
        return px(style.font_size);
    if (name == "font-weight")
        return std::to_string(style.font_weight);
    if (name == "font-style") {
        switch (style.font_style) {
        case FontStyle::Normal: return "normal";
        case FontStyle::Italic: return "italic";
        case FontStyle::Oblique: return "oblique";
        }
    }
    if (name == "font-family") {
        if (!style.font_family)
            return "serif";
        std::string out;
        for (std::string const& family : *style.font_family) {
            if (!out.empty())
                out += ", ";
            bool const spaces = family.find(' ') != std::string::npos;
            out += spaces ? "\"" + family + "\"" : family;
        }
        return out;
    }
    if (name == "line-height") {
        switch (style.line_height.kind) {
        case LineHeight::Kind::Normal: return "normal";
        case LineHeight::Kind::Number: return px(style.line_height.value * style.font_size);
        case LineHeight::Kind::Px: return px(style.line_height.value);
        }
    }
    if (name == "text-align") {
        if (style.text_align_blocks)
            return style.text_align == TextAlign::Left ? "-webkit-left" : style.text_align == TextAlign::Right ? "-webkit-right" : "-webkit-center";
        switch (style.text_align) {
        case TextAlign::Start: return "start";
        case TextAlign::End: return "end";
        case TextAlign::Left: return "left";
        case TextAlign::Right: return "right";
        case TextAlign::Center: return "center";
        case TextAlign::Justify: return "justify";
        case TextAlign::MatchParent: return "match-parent";
        }
    }
    if (name.starts_with("text-decoration") || name.starts_with("text-underline")) {
        // css-text-decor-4: each longhand as computed; the shorthand by its
        // shortest form, what is at its initial value left out.
        auto const lines_text = [&]() -> std::string {
            std::string out;
            auto const add = [&](std::uint8_t bit, char const* word) {
                if (style.text_decoration_line & bit)
                    out += (out.empty() ? "" : " ") + std::string(word);
            };
            add(DecorationLine::Underline, "underline");
            add(DecorationLine::Overline, "overline");
            add(DecorationLine::LineThrough, "line-through");
            add(DecorationLine::Blink, "blink");
            add(DecorationLine::SpellingError, "spelling-error");
            add(DecorationLine::GrammarError, "grammar-error");
            return out.empty() ? "none" : out;
        };
        auto const style_text = [&]() -> std::string {
            switch (style.text_decoration_style) {
            case DecorationStyle::Solid: return "solid";
            case DecorationStyle::Double: return "double";
            case DecorationStyle::Dotted: return "dotted";
            case DecorationStyle::Dashed: return "dashed";
            case DecorationStyle::Wavy: return "wavy";
            }
            return "solid";
        };
        auto const line_length_text = [&](DecorationLength const& length) -> std::string {
            switch (length.kind) {
            case DecorationLength::Kind::Auto: return "auto";
            case DecorationLength::Kind::FromFont: return "from-font";
            case DecorationLength::Kind::Length: return px(length.value);
            case DecorationLength::Kind::Percent: return length_text(css::LengthPercent::calc(length.plus, length.value));
            }
            return "auto";
        };
        std::string const color = color_text(style.text_decoration_current_color ? style.color : style.text_decoration_color);
        if (name == "text-decoration-line")
            return lines_text();
        if (name == "text-decoration-style")
            return style_text();
        if (name == "text-decoration-color")
            return color;
        if (name == "text-decoration-thickness")
            return line_length_text(style.text_decoration_thickness);
        if (name == "text-underline-offset")
            return line_length_text(style.text_underline_offset);
        if (name == "text-decoration-skip-ink")
            return style.text_decoration_skip_ink == SkipInk::None ? "none"
                : style.text_decoration_skip_ink == SkipInk::All   ? "all"
                                                                    : "auto";
        if (name == "text-underline-position") {
            return underline_position_text(style.text_underline_position);
        }
        if (name == "text-decoration") {
            std::string out = style.text_decoration_line != 0 ? lines_text() : "";
            auto const add = [&](std::string const& part) { out += (out.empty() ? "" : " ") + part; };
            if (style.text_decoration_thickness.kind != DecorationLength::Kind::Auto)
                add(line_length_text(style.text_decoration_thickness));
            if (style.text_decoration_style != DecorationStyle::Solid)
                add(style_text());
            if (!style.text_decoration_current_color)
                add(color);
            return out.empty() ? "none" : out;
        }
    }
    // The logical properties read as the physical ones they map to in the
    // element's own writing mode (css-logical-1 §4).
    {
        bool const vertical = is_vertical(style.writing_mode);
        bool const rtl = style.direction == Direction::Rtl;
        bool const blocks_left = style.writing_mode == WritingMode::VerticalRl || style.writing_mode == WritingMode::SidewaysRl;
        std::string_view const block_start = vertical ? (blocks_left ? "right" : "left") : "top";
        std::string_view const block_end = vertical ? (blocks_left ? "left" : "right") : "bottom";
        std::string_view const inline_start = vertical ? (rtl ? "bottom" : "top") : (rtl ? "right" : "left");
        std::string_view const inline_end = vertical ? (rtl ? "top" : "bottom") : (rtl ? "left" : "right");
        auto const physical = [&](std::string_view logical) -> std::optional<std::string> {
            std::string_view const sides[4] = { block_start, block_end, inline_start, inline_end };
            static constexpr std::string_view suffixes[4] = { "block-start", "block-end", "inline-start", "inline-end" };
            for (std::string_view const prefix : { std::string_view("inset-"), std::string_view("margin-"), std::string_view("padding-"),
                     std::string_view("scroll-margin-"), std::string_view("scroll-padding-"), std::string_view("overflow-clip-margin-") }) {
                if (!logical.starts_with(prefix))
                    continue;
                for (int i = 0; i < 4; ++i) {
                    if (logical.substr(prefix.size()) == suffixes[i])
                        return (prefix == "inset-" ? std::string() : std::string(prefix)) + std::string(sides[i]);
                }
            }
            for (int i = 0; i < 4; ++i) {
                std::string const border = "border-" + std::string(suffixes[i]);
                for (std::string_view const part : { "-color", "-style", "-width" }) {
                    if (logical == border + std::string(part))
                        return "border-" + std::string(sides[i]) + std::string(part);
                }
            }
            // A corner by its block side and its inline side.
            if (logical.starts_with("border-") && logical.ends_with("-radius") && logical.size() > 14) {
                std::string_view const corner = logical.substr(7, logical.size() - 14);
                for (int b = 0; b < 2; ++b) {
                    for (int i = 2; i < 4; ++i) {
                        if (corner != std::string(b == 0 ? "start" : "end") + (i == 2 ? "-start" : "-end"))
                            continue;
                        std::string_view const up_or_down = vertical ? sides[i] : sides[b];
                        std::string_view const side = vertical ? sides[b] : sides[i];
                        return "border-" + std::string(up_or_down) + "-" + std::string(side) + "-radius";
                    }
                }
            }
            std::string_view const inline_size = vertical ? "height" : "width";
            std::string_view const block_size = vertical ? "width" : "height";
            if (logical == "overflow-inline") return vertical ? "overflow-y" : "overflow-x";
            if (logical == "overflow-block") return vertical ? "overflow-x" : "overflow-y";
            if (logical == "overscroll-behavior-inline") return vertical ? "overscroll-behavior-y" : "overscroll-behavior-x";
            if (logical == "overscroll-behavior-block") return vertical ? "overscroll-behavior-x" : "overscroll-behavior-y";
            if (logical == "inline-size") return std::string(inline_size);
            if (logical == "block-size") return std::string(block_size);
            if (logical == "min-inline-size") return "min-" + std::string(inline_size);
            if (logical == "min-block-size") return "min-" + std::string(block_size);
            if (logical == "max-inline-size") return "max-" + std::string(inline_size);
            if (logical == "max-block-size") return "max-" + std::string(block_size);
            return std::nullopt;
        };
        if (std::optional<std::string> const mapped = physical(name))
            return computed_property(in, element, style, *mapped, resolved);
        // The shorthand of one axis: its start and its end, one value when they agree.
        if ((name.ends_with("-inline") || name.ends_with("-block")) && physical(name + "-start")) {
            std::string const start = computed_property(in, element, style, name + "-start", resolved);
            std::string const end = computed_property(in, element, style, name + "-end", resolved);
            return start == end ? start : start + " " + end;
        }
    }
    if (is_inline_layout_property(name))
        return inline_layout_text(style, name);
    if (name == "writing-mode") {
        switch (style.writing_mode) {
        case WritingMode::HorizontalTb: return "horizontal-tb";
        case WritingMode::VerticalRl: return "vertical-rl";
        case WritingMode::VerticalLr: return "vertical-lr";
        case WritingMode::SidewaysRl: return "sideways-rl";
        case WritingMode::SidewaysLr: return "sideways-lr";
        }
    }
    if (name == "text-orientation")
        return style.text_orientation == TextOrientation::Mixed ? "mixed"
            : style.text_orientation == TextOrientation::Upright ? "upright" : "sideways";
    if (name == "unicode-bidi") {
        switch (style.unicode_bidi) {
        case UnicodeBidi::Normal: return "normal";
        case UnicodeBidi::Embed: return "embed";
        case UnicodeBidi::Isolate: return "isolate";
        case UnicodeBidi::BidiOverride: return "bidi-override";
        case UnicodeBidi::IsolateOverride: return "isolate-override";
        case UnicodeBidi::Plaintext: return "plaintext";
        }
    }
    if (name == "text-align-last") {
        switch (style.text_align_last) {
        case TextAlignLast::Auto: return "auto";
        case TextAlignLast::Start: return "start";
        case TextAlignLast::End: return "end";
        case TextAlignLast::Left: return "left";
        case TextAlignLast::Right: return "right";
        case TextAlignLast::Center: return "center";
        case TextAlignLast::Justify: return "justify";
        case TextAlignLast::MatchParent: return "match-parent";
        }
    }
    if (name == "text-justify") {
        switch (style.text_justify) {
        case TextJustify::Auto: return "auto";
        case TextJustify::None: return "none";
        case TextJustify::InterWord: return "inter-word";
        case TextJustify::InterCharacter: return "inter-character";
        }
    }
    if (name == "text-indent")
        return length_text(style.text_indent);
    if (name == "caption-side")
        return style.caption_side == CaptionSide::Top ? "top" : "bottom";
    if (name == "empty-cells")
        return style.empty_cells == EmptyCells::Show ? "show" : "hide";
    if (name == "table-layout")
        return style.table_layout == TableLayout::Auto ? "auto" : "fixed";
    if (name == "list-style-type")
        return style.list_style_type.css_text();
    if (name == "quotes") {
        if (!style.quotes)
            return "auto";
        if (style.quotes->empty())
            return "none";
        std::string text;
        for (auto const& [open, close] : *style.quotes) {
            if (!text.empty())
                text += ' ';
            text += css_string_text(open) + ' ' + css_string_text(close);
        }
        return text;
    }
    if (name == "counter-reset" || name == "counter-increment" || name == "counter-set") {
        CounterOps const* const ops = name == "counter-reset" ? style.counter_reset.get()
            : name == "counter-increment"                     ? style.counter_increment.get()
                                                              : style.counter_set.get();
        if (!ops || ops->empty())
            return "none";
        std::string text;
        for (CounterOp const& op : *ops) {
            if (!text.empty())
                text += ' ';
            text += op.name + ' ' + std::to_string(op.value);
        }
        return text;
    }
    if (name == "fill" || name == "stroke") {
        SvgPaint const& paint = name == "fill" ? style.fill : style.stroke;
        switch (paint.kind) {
        case SvgPaint::Kind::None: return "none";
        case SvgPaint::Kind::Color: return color_text(paint.color);
        case SvgPaint::Kind::CurrentColor: return color_text(style.color);
        case SvgPaint::Kind::Reference:
            return "url(\"#" + paint.reference + "\")" + (paint.has_fallback ? " " + color_text(paint.color) : std::string());
        }
    }
    if (name == "fill-opacity")
        return js::number_to_utf8(static_cast<double>(style.fill_opacity));
    if (name == "stroke-opacity")
        return js::number_to_utf8(static_cast<double>(style.stroke_opacity));
    if (name == "stop-opacity")
        return js::number_to_utf8(static_cast<double>(style.stop_opacity));
    if (name == "stop-color")
        return color_text(style.stop_color);
    if (name == "fill-rule")
        return style.fill_rule == FillRule::NonZero ? "nonzero" : "evenodd";
    if (name == "stroke-width")
        return length_text(style.stroke_width);
    if (name == "stroke-linecap")
        return style.stroke_linecap == StrokeLineCap::Butt ? "butt" : style.stroke_linecap == StrokeLineCap::Round ? "round" : "square";
    if (name == "stroke-linejoin")
        return style.stroke_linejoin == StrokeLineJoin::Miter ? "miter" : style.stroke_linejoin == StrokeLineJoin::Round ? "round" : "bevel";
    if (name == "stroke-miterlimit")
        return js::number_to_utf8(static_cast<double>(style.stroke_miterlimit));
    if (name == "stroke-dashoffset")
        return px(style.stroke_dashoffset);
    if (name == "clip-rule")
        return style.clip_rule == FillRule::NonZero ? "nonzero" : "evenodd";
    if (name == "color-interpolation" || name == "color-interpolation-filters") {
        css::SvgColorSpace const space = name == "color-interpolation" ? style.color_interpolation : style.color_interpolation_filters;
        return space == css::SvgColorSpace::Auto ? "auto" : space == css::SvgColorSpace::Srgb ? "srgb" : "linearrgb";
    }
    if (name == "shape-rendering") {
        static constexpr char const* words[] = { "auto", "optimizespeed", "crispedges", "geometricprecision" };
        return words[static_cast<std::size_t>(style.shape_rendering)];
    }
    if (name == "text-rendering") {
        static constexpr char const* words[] = { "auto", "optimizespeed", "optimizelegibility", "geometricprecision" };
        return words[static_cast<std::size_t>(style.text_rendering)];
    }
    if (name == "text-anchor") {
        static constexpr char const* words[] = { "start", "middle", "end" };
        return words[static_cast<std::size_t>(style.text_anchor)];
    }
    if (name == "paint-order") {
        static constexpr char const* words[] = { "normal", "fill", "fill markers", "stroke", "stroke markers", "markers", "markers stroke" };
        return words[static_cast<std::size_t>(style.paint_order)];
    }
    if (name == "marker-start" || name == "marker-mid" || name == "marker-end" || name == "marker") {
        auto const text = [](css::MarkerReference const& marker) { return marker ? "url(\"" + *marker + "\")" : std::string("none"); };
        if (name == "marker") {
            // The shorthand has a value when the three agree.
            std::string const start = text(style.marker_start);
            return start == text(style.marker_mid) && start == text(style.marker_end) ? start : std::string();
        }
        return text(name == "marker-start" ? style.marker_start : name == "marker-mid" ? style.marker_mid : style.marker_end);
    }
    if (name == "cx" || name == "cy" || name == "r" || name == "rx" || name == "ry" || name == "x" || name == "y") {
        css::SvgGeometry const& g = style.svg_geometry();
        return length_text(name == "cx" ? g.cx : name == "cy" ? g.cy : name == "r" ? g.r : name == "rx" ? g.rx : name == "ry" ? g.ry
                : name == "x"                                                                                            ? g.x
                                                                                                                         : g.y);
    }
    if (name == "d")
        return style.svg_geometry().d ? "path(\"" + *style.svg_geometry().d + "\")" : std::string("none");
    if (name == "flood-color")
        return color_text(style.svg_geometry().flood_color_current ? style.color : style.svg_geometry().flood_color);
    if (name == "lighting-color")
        return color_text(style.svg_geometry().lighting_color_current ? style.color : style.svg_geometry().lighting_color);
    if (name == "flood-opacity")
        return js::number_to_utf8(static_cast<double>(style.svg_geometry().flood_opacity));
    if (name == "vector-effect") {
        static constexpr char const* words[] = { "none", "non-scaling-stroke", "non-scaling-size", "non-rotation", "fixed-position" };
        return words[static_cast<std::size_t>(style.svg_geometry().vector_effect)];
    }
    if (name == "stroke-dasharray") {
        if (!style.stroke_dasharray || style.stroke_dasharray->empty())
            return "none";
        std::string text;
        for (float const dash : *style.stroke_dasharray) {
            if (!text.empty())
                text += ", ";
            text += px(dash);
        }
        return text;
    }
    if (name == "text-transform") {
        switch (style.text_transform) {
        case TextTransform::None: return "none";
        case TextTransform::Capitalize: return "capitalize";
        case TextTransform::Uppercase: return "uppercase";
        case TextTransform::Lowercase: return "lowercase";
        case TextTransform::MathAuto: return "math-auto";
        }
    }
    if (name == "white-space") {
        switch (style.white_space) {
        case WhiteSpace::Normal: return "normal";
        case WhiteSpace::Pre: return "pre";
        case WhiteSpace::NoWrap: return "nowrap";
        case WhiteSpace::PreWrap: return "pre-wrap";
        case WhiteSpace::PreLine: return "pre-line";
        case WhiteSpace::BreakSpaces: return "break-spaces";
        }
    }
    if (name == "word-break") {
        switch (style.word_break) {
        case WordBreak::Normal: return "normal";
        case WordBreak::BreakAll: return "break-all";
        case WordBreak::KeepAll: return "keep-all";
        case WordBreak::BreakWord: return "break-word";
        case WordBreak::Manual: return "manual";
        case WordBreak::AutoPhrase: return "auto-phrase";
        }
    }
    if (name == "hyphens") {
        switch (style.hyphens) {
        case Hyphens::None: return "none";
        case Hyphens::Manual: return "manual";
        case Hyphens::Auto: return "auto";
        }
    }
    if (name == "hyphenate-character") {
        if (!style.hyphenate_character)
            return "auto";
        std::string quoted = "\"";
        for (char const c : *style.hyphenate_character) {
            if (c == '"' || c == '\\')
                quoted.push_back('\\');
            quoted.push_back(c);
        }
        return quoted + "\"";
    }
    if (name == "font-stretch")
        return std::to_string(style.font_stretch) + "%";
    if (name == "font-kerning") {
        switch (style.font_kerning) {
        case FontKerning::Auto: return "auto";
        case FontKerning::Normal: return "normal";
        case FontKerning::None: return "none";
        }
    }
    if (name == "font-feature-settings")
        return css::font_feature_settings_text(style.font_feature_settings);
    if (name == "font-variation-settings")
        return css::font_variation_settings_text(style.font_variation_settings);
    if (name == "font-variant")
        return css::font_variant_text(style.font_variant);
    if (name == "font-language-override")
        return css::font_language_override_text(style.font_language_override);
    if (name == "font") {
        // The shorthand (css-fonts-4 §2.7) says what CSS 2's font said, with
        // font-width's keywords: style, small-caps, weight and width where
        // they are not normal, the size with the line-height after a slash,
        // and the families. Longhands it cannot write, or resets it cannot
        // say, leave it empty, as CSSOM serializes a shorthand that cannot
        // represent its longhands.
        FontVariant small_caps;
        small_caps.caps = FontVariantCaps::SmallCaps;
        if ((style.font_variant != FontVariant {} && style.font_variant != small_caps) || style.font_feature_settings || style.font_variation_settings
            || style.font_kerning != FontKerning::Auto || !style.font_language_override.empty())
            return "";
        struct Width {
            int percent;
            char const* keyword;
        };
        static constexpr Width widths[] = { { 50, "ultra-condensed" }, { 62, "extra-condensed" }, { 75, "condensed" },
            { 87, "semi-condensed" }, { 100, "" }, { 112, "semi-expanded" }, { 125, "expanded" }, { 150, "extra-expanded" },
            { 200, "ultra-expanded" } };
        char const* width = nullptr;
        for (Width const& candidate : widths) {
            if (candidate.percent == style.font_stretch)
                width = candidate.keyword;
        }
        if (!width)
            return "";
        std::string out;
        auto const add = [&](std::string const& word) {
            if (!word.empty())
                out += (out.empty() ? "" : " ") + word;
        };
        if (style.font_style != FontStyle::Normal)
            add(computed_property(in, element, style, "font-style", resolved));
        if (style.font_variant.caps == FontVariantCaps::SmallCaps)
            add("small-caps");
        if (style.font_weight != 400)
            add(std::to_string(style.font_weight));
        add(width);
        std::string size = px(style.font_size);
        if (style.line_height.kind != LineHeight::Kind::Normal)
            size += " / " + computed_property(in, element, style, "line-height", resolved);
        add(size);
        add(computed_property(in, element, style, "font-family", resolved));
        return out;
    }
    if (css::is_font_variant_longhand(name))
        return css::font_variant_longhand_text(name, style.font_variant);
    if (name == "font-synthesis-weight")
        return style.font_synthesis_weight ? "auto" : "none";
    if (name == "font-synthesis-small-caps")
        return style.font_synthesis_small_caps ? "auto" : "none";
    if (name == "font-synthesis-position")
        return style.font_synthesis_position ? "auto" : "none";
    if (name == "font-synthesis-style") {
        switch (style.font_synthesis_style) {
        case FontSynthesisStyle::Auto: return "auto";
        case FontSynthesisStyle::None: return "none";
        case FontSynthesisStyle::ObliqueOnly: return "oblique-only";
        }
    }
    if (name == "font-synthesis") {
        // What may be faked, named in the grammar's order; none when nothing may.
        std::string out;
        auto const add = [&](char const* word) {
            if (!out.empty())
                out += ' ';
            out += word;
        };
        if (style.font_synthesis_weight)
            add("weight");
        if (style.font_synthesis_style == FontSynthesisStyle::Auto)
            add("style");
        else if (style.font_synthesis_style == FontSynthesisStyle::ObliqueOnly)
            add("oblique-only");
        if (style.font_synthesis_small_caps)
            add("small-caps");
        if (style.font_synthesis_position)
            add("position");
        return out.empty() ? "none" : out;
    }
    if (name == "overflow-wrap" || name == "word-wrap") {
        switch (style.overflow_wrap) {
        case OverflowWrap::Normal: return "normal";
        case OverflowWrap::BreakWord: return "break-word";
        case OverflowWrap::Anywhere: return "anywhere";
        }
    }
    if (name == "line-break") {
        switch (style.line_break) {
        case LineBreakMode::Auto: return "auto";
        case LineBreakMode::Loose: return "loose";
        case LineBreakMode::Normal: return "normal";
        case LineBreakMode::Strict: return "strict";
        case LineBreakMode::Anywhere: return "anywhere";
        }
    }
    if (name == "direction")
        return style.direction == Direction::Rtl ? "rtl" : "ltr";
    if (name == "letter-spacing")
        return style.letter_spacing == 0 ? "normal" : px(style.letter_spacing);
    if (name == "word-spacing")
        return px(style.word_spacing);
    auto const border = [&](BorderSide const& side, std::string_view part) -> std::string {
        if (part == "width")
            return px(side.width);
        if (part == "style")
            return border_style_text(side.style);
        return color_text(side.current_color ? style.color : side.color);
    };
    for (auto const& [prefix, side] : { std::pair { "border-top-", &style.border_top }, std::pair { "border-right-", &style.border_right },
             std::pair { "border-bottom-", &style.border_bottom }, std::pair { "border-left-", &style.border_left } }) {
        if (std::string_view const part = std::string_view(name).substr(std::min(name.size(), std::string_view(prefix).size()));
            name.starts_with(prefix) && (part == "width" || part == "style" || part == "color"))
            return border(*side, part);
    }
    if (name.starts_with("--"))
        return custom_property_text(style, name);
    // The shorthands of the box: each side's value, as few as say them all.
    if (name == "margin" || name == "padding") {
        auto const side = [&](std::string const& which) { return computed_property(in, element, style, name + "-" + which, resolved); };
        return sides_text(side("top"), side("right"), side("bottom"), side("left"));
    }
    if (name == "border-width" || name == "border-style" || name == "border-color") {
        std::string const part = name.substr(7);
        return sides_text(border(style.border_top, part), border(style.border_right, part), border(style.border_bottom, part),
            border(style.border_left, part));
    }
    if (name == "border" || name == "border-top" || name == "border-right" || name == "border-bottom" || name == "border-left") {
        auto const whole = [&](BorderSide const& side) { return border(side, "width") + " " + border(side, "style") + " " + border(side, "color"); };
        if (name == "border-top") return whole(style.border_top);
        if (name == "border-right") return whole(style.border_right);
        if (name == "border-bottom") return whole(style.border_bottom);
        if (name == "border-left") return whole(style.border_left);
        std::string const top = whole(style.border_top);
        // The shorthand stands for all four sides only when they agree.
        return top == whole(style.border_right) && top == whole(style.border_bottom) && top == whole(style.border_left) ? top : "";
    }
    auto const corner = [](CornerRadius const& radius) { return pair_text(length_text(radius.x), length_text(radius.y)); };
    if (name == "border-top-left-radius") return corner(style.border_top_left_radius);
    if (name == "border-top-right-radius") return corner(style.border_top_right_radius);
    if (name == "border-bottom-right-radius") return corner(style.border_bottom_right_radius);
    if (name == "border-bottom-left-radius") return corner(style.border_bottom_left_radius);
    if (name == "border-radius") {
        CornerRadius const* const corners[] = { &style.border_top_left_radius, &style.border_top_right_radius,
            &style.border_bottom_right_radius, &style.border_bottom_left_radius };
        std::string const horizontal = sides_text(length_text(corners[0]->x), length_text(corners[1]->x), length_text(corners[2]->x), length_text(corners[3]->x));
        std::string const vertical = sides_text(length_text(corners[0]->y), length_text(corners[1]->y), length_text(corners[2]->y), length_text(corners[3]->y));
        return horizontal == vertical ? horizontal : horizontal + " / " + vertical;
    }
    if (name == "border-collapse")
        return style.border_collapse == BorderCollapse::Collapse ? "collapse" : "separate";
    if (name == "border-spacing")
        return length_text(style.border_spacing_horizontal) + " " + length_text(style.border_spacing_vertical);
    // The outline: a width of zero while it has no style (css-ui-4 §3.2).
    bool const outlined = style.outline.automatic || style.outline.style != BorderStyle::None;
    std::string const outline_style = style.outline.automatic ? "auto" : border_style_text(style.outline.style);
    std::string const outline_color = color_text(style.outline.current_color ? style.color : style.outline.color);
    std::string const outline_width = px(outlined ? style.outline.width : 0);
    if (name == "outline-style") return outline_style;
    if (name == "outline-color") return outline_color;
    if (name == "outline-width") return outline_width;
    if (name == "outline-offset") return px(style.outline.offset);
    if (name == "outline") return outline_color + " " + outline_style + " " + outline_width;
    // Flex containers and items.
    auto const direction_text = [&] {
        switch (style.flex_direction) {
        case FlexDirection::Row: return "row";
        case FlexDirection::RowReverse: return "row-reverse";
        case FlexDirection::Column: return "column";
        case FlexDirection::ColumnReverse: return "column-reverse";
        }
        return "row";
    };
    auto const wrap_text = [&] {
        switch (style.flex_wrap) {
        case FlexWrap::NoWrap: return "nowrap";
        case FlexWrap::Wrap: return "wrap";
        case FlexWrap::WrapReverse: return "wrap-reverse";
        }
        return "nowrap";
    };
    if (name == "flex-direction") return direction_text();
    if (name == "flex-wrap") return wrap_text();
    if (name == "flex-flow") return std::string(direction_text()) + " " + wrap_text();
    if (name == "flex-grow") return number_text(style.flex_grow);
    if (name == "flex-shrink") return number_text(style.flex_shrink);
    if (name == "flex-basis") return length_text(style.flex_basis);
    if (name == "flex") return number_text(style.flex_grow) + " " + number_text(style.flex_shrink) + " " + length_text(style.flex_basis);
    if (name == "order") return std::to_string(style.order);
    // Alignment, as written.
    if (std::optional<css::AlignmentProperty> const property = css::alignment_property(name))
        return css::alignment_text(css::alignment_of(style, *property));
    if (auto const shorthand = css::place_shorthand(name))
        return css::place_text(css::alignment_of(style, shorthand->first), css::alignment_of(style, shorthand->second));
    // The gutters.
    if (name == "row-gap" || name == "grid-row-gap") return gap_text(style.row_gap, style.row_gap_normal);
    if (name == "column-gap" || name == "grid-column-gap") return gap_text(style.column_gap, style.column_gap_normal);
    if (name == "gap" || name == "grid-gap")
        return pair_text(gap_text(style.row_gap, style.row_gap_normal), gap_text(style.column_gap, style.column_gap_normal));
    // Columns (css-multicol-1) and breaks (css-break-3).
    if (name == "column-count") return style.column_count > 0 ? std::to_string(style.column_count) : "auto";
    if (name == "column-width") return style.column_width ? px(*style.column_width) : "auto";
    if (name == "columns") {
        if (!style.column_width && style.column_count == 0)
            return "auto";
        if (!style.column_width)
            return std::to_string(style.column_count);
        if (style.column_count == 0)
            return px(*style.column_width);
        return px(*style.column_width) + " " + std::to_string(style.column_count);
    }
    if (name == "column-rule-width") return px(style.column_rule.width);
    if (name == "column-rule-style") return border_style_text(style.column_rule.style);
    if (name == "column-rule-color")
        return color_text(style.column_rule.current_color ? style.color : style.column_rule.color);
    if (name == "column-rule") {
        std::string out = px(style.column_rule.width);
        if (style.column_rule.style != css::BorderStyle::None)
            out += " " + border_style_text(style.column_rule.style);
        return out + " " + color_text(style.column_rule.current_color ? style.color : style.column_rule.color);
    }
    if (name == "column-span") return style.column_span_all ? "all" : "none";
    if (name == "column-fill") {
        switch (style.column_fill) {
        case css::ComputedStyle::ColumnFill::Balance: return "balance";
        case css::ComputedStyle::ColumnFill::Auto: return "auto";
        case css::ComputedStyle::ColumnFill::BalanceAll: return "balance-all";
        }
    }
    if (name == "break-before" || name == "break-after" || name == "page-break-before" || name == "page-break-after") {
        using B = css::ComputedStyle::BreakBetween;
        B const value = name.ends_with("before") ? style.break_before : style.break_after;
        if (name.starts_with("page-break")) {
            // The legacy name reads back what it can say (css-break-3 §3.4).
            switch (value) {
            case B::Auto: return "auto";
            case B::Avoid: return "avoid";
            case B::Page: return "always";
            case B::Left: return "left";
            case B::Right: return "right";
            default: return "";
            }
        }
        static constexpr char const* words[] = { "auto", "avoid", "avoid-page", "avoid-column", "avoid-region", "page",
            "left", "right", "recto", "verso", "column", "region", "always", "all" };
        return words[static_cast<std::size_t>(value)];
    }
    if (name == "break-inside" || name == "page-break-inside") {
        using B = css::ComputedStyle::BreakInside;
        if (name == "page-break-inside")
            return style.break_inside == B::Auto ? "auto" : style.break_inside == B::Avoid ? "avoid" : "";
        static constexpr char const* words[] = { "auto", "avoid", "avoid-page", "avoid-column", "avoid-region" };
        return words[static_cast<std::size_t>(style.break_inside)];
    }
    if (name == "orphans") return std::to_string(style.orphans);
    if (name == "widows") return std::to_string(style.widows);
    if (name == "color-scheme") return style.color_scheme.written ? *style.color_scheme.written : std::string("normal");
    if (name == "box-decoration-break") return style.box_decoration_clone ? "clone" : "slice";
    // Grid containers and items.
    if (name == "grid-template-columns") return track_list_text(style.grid_template_columns);
    if (name == "grid-template-rows") return track_list_text(style.grid_template_rows);
    if (name == "grid-template-areas") return grid_areas_text(style.grid_template_areas);
    if (name == "grid-lanes-direction") return grid_lanes_direction_text(style.grid_lanes_direction);
    if (name == "grid-lanes-pack") return style.grid_lanes_dense ? "dense" : "normal";
    if (name == "grid-lanes") return grid_lanes_text(style);
    if (name == "flow-tolerance" || name == "fit-tolerance") {
        switch (style.flow_tolerance.kind) {
        case css::FlowTolerance::Kind::Normal: return "normal";
        case css::FlowTolerance::Kind::Infinite: return "infinite";
        case css::FlowTolerance::Kind::Length: return length_text(style.flow_tolerance.length);
        }
    }
    if (name == "grid-auto-columns" || name == "grid-auto-rows") {
        std::shared_ptr<std::vector<TrackSize> const> const& sizes = name == "grid-auto-columns" ? style.grid_auto_columns : style.grid_auto_rows;
        if (!sizes || sizes->empty())
            return "auto";
        std::string out;
        for (TrackSize const& size : *sizes)
            out += (out.empty() ? "" : " ") + track_size_text(size);
        return out;
    }
    if (name == "grid-auto-flow") {
        switch (style.grid_auto_flow) {
        case GridAutoFlow::Row: return "row";
        case GridAutoFlow::Column: return "column";
        case GridAutoFlow::RowDense: return "row dense";
        case GridAutoFlow::ColumnDense: return "column dense";
        }
    }
    if (name == "grid-row-start") return grid_line_text(style.grid_row_start);
    if (name == "grid-row-end") return grid_line_text(style.grid_row_end);
    if (name == "grid-column-start") return grid_line_text(style.grid_column_start);
    if (name == "grid-column-end") return grid_line_text(style.grid_column_end);
    if (name == "grid-row") return grid_lines_text({ &style.grid_row_start, &style.grid_row_end });
    if (name == "grid-column") return grid_lines_text({ &style.grid_column_start, &style.grid_column_end });
    if (name == "grid-area")
        return grid_lines_text({ &style.grid_row_start, &style.grid_column_start, &style.grid_row_end, &style.grid_column_end });
    if (name == "transform" || name == "-webkit-transform") {
        // The resolved value (css-transforms-1 §9): the matrix the list
        // comes to against the element's own box, in CSS px.
        if (!style.transforms || !style.transforms->list)
            return "none";
        double const scale = in.hooks.device_scale > 0 ? static_cast<double>(in.hooks.device_scale) : 1.0;
        double width = 0;
        double height = 0;
        if (std::optional<LayoutBox> const b = box_of()) {
            width = static_cast<double>(b->width) * scale;
            height = static_cast<double>(b->height) * scale;
        }
        css::Matrix4 matrix = style.transforms->list->matrix(width, height);
        for (std::size_t i = 0; i < 3; ++i) {
            matrix.m[3][i] /= scale;
            matrix.m[i][3] *= scale;
        }
        return css::serialize(matrix);
    }
    if (name == "translate")
        return style.transforms && style.transforms->translate ? css::serialize(*style.transforms->translate) : "none";
    if (name == "rotate")
        return style.transforms && style.transforms->rotate ? css::serialize(*style.transforms->rotate) : "none";
    if (name == "scale")
        return style.transforms && style.transforms->scale ? css::serialize(*style.transforms->scale) : "none";
    if (name == "transform-origin" || name == "-webkit-transform-origin" || name == "perspective-origin"
        || name == "-webkit-perspective-origin") {
        // Resolved against the box when there is one: two lengths, and a
        // third when the origin stands off the page.
        css::Transforms const initial;
        css::Transforms const& t = style.transforms ? *style.transforms : initial;
        bool const of_transform = name.ends_with("transform-origin");
        css::TransformLength const& x = of_transform ? t.origin_x : t.perspective_origin_x;
        css::TransformLength const& y = of_transform ? t.origin_y : t.perspective_origin_y;
        std::optional<LayoutBox> const b = box_of();
        auto const text = [&](css::TransformLength const& length, float size) -> std::string {
            if (b)
                return px(static_cast<float>(length.resolve(static_cast<double>(size))));
            if (length.percent == 0)
                return px(static_cast<float>(length.px));
            if (length.px == 0)
                return js::number_to_utf8(length.percent) + "%";
            return "calc(" + js::number_to_utf8(length.percent) + (length.px < 0 ? "% - " + px(static_cast<float>(-length.px)) : "% + " + px(static_cast<float>(length.px))) + ")";
        };
        std::string out = text(x, b ? b->width : 0) + " " + text(y, b ? b->height : 0);
        if (of_transform && t.origin_z != 0)
            out += " " + px(static_cast<float>(t.origin_z));
        return out;
    }
    if (name == "transform-box") {
        switch (style.transforms ? style.transforms->box : css::TransformBox::ViewBox) {
        case css::TransformBox::ViewBox: return "view-box";
        case css::TransformBox::ContentBox: return "content-box";
        case css::TransformBox::BorderBox: return "border-box";
        case css::TransformBox::FillBox: return "fill-box";
        case css::TransformBox::StrokeBox: return "stroke-box";
        }
    }
    if (name == "transform-style" || name == "-webkit-transform-style")
        return style.transforms && style.transforms->preserve_3d ? "preserve-3d" : "flat";
    if (name == "backface-visibility" || name == "-webkit-backface-visibility")
        return style.transforms && style.transforms->backface_hidden ? "hidden" : "visible";
    if (name == "pointer-events")
        return style.pointer_events ? std::string(css::ComputedStyle::pointer_events_keywords[style.pointer_events_keyword]) : "none";
    if (name == "interactivity")
        return style.inert ? "inert" : "auto";
    if (name == "filter" || name == "-webkit-filter" || name == "backdrop-filter" || name == "-webkit-backdrop-filter") {
        std::shared_ptr<css::FilterList const> const& list = name.ends_with("backdrop-filter") ? style.backdrop_filter : style.filter;
        if (!list)
            return "none";
        std::string out;
        for (css::FilterFunction const& function : *list) {
            using Kind = css::FilterFunction::Kind;
            auto const number = [&] { return js::number_to_utf8(std::round(static_cast<double>(function.amount) * 1000) / 1000); };
            out += out.empty() ? "" : " ";
            switch (function.kind) {
            case Kind::Blur: out += "blur(" + px(function.amount) + ")"; break;
            case Kind::Brightness: out += "brightness(" + number() + ")"; break;
            case Kind::Contrast: out += "contrast(" + number() + ")"; break;
            case Kind::Grayscale: out += "grayscale(" + number() + ")"; break;
            case Kind::Invert: out += "invert(" + number() + ")"; break;
            case Kind::Opacity: out += "opacity(" + number() + ")"; break;
            case Kind::Saturate: out += "saturate(" + number() + ")"; break;
            case Kind::Sepia: out += "sepia(" + number() + ")"; break;
            case Kind::HueRotate: out += "hue-rotate(" + number() + "deg)"; break;
            case Kind::Reference: out += "url(\"" + function.reference + "\")"; break;
            case Kind::DropShadow:
                out += "drop-shadow(" + color_text(function.current_color ? style.color : function.color) + " " + px(function.x) + " "
                    + px(function.y) + " " + px(function.amount) + ")";
                break;
            }
        }
        return out;
    }
    if (name == "list-style-image")
        return style.list_style_image ? image_text(*style.list_style_image) : "none";
    if (name == "list-style-position")
        return style.list_style_position == css::ListStylePosition::Inside ? "inside" : "outside";
    if (name == "clip") {
        if (!style.clip)
            return "auto";
        auto const side = [](std::optional<float> const& value) { return value ? px(*value) : std::string("auto"); };
        return "rect(" + side(style.clip->top) + ", " + side(style.clip->right) + ", " + side(style.clip->bottom) + ", "
            + side(style.clip->left) + ")";
    }
    if (name == "clip-path" || name == "-webkit-clip-path") {
        if (!style.clip_path)
            return "none";
        return css::clip_path_text(*style.clip_path, css::ClipPath::Box::Border, length_text);
    }
    if (name.starts_with("shape-")) {
        css::ShapeOutside const initial;
        css::ShapeOutside const& shape = style.shape_outside ? *style.shape_outside : initial;
        if (name == "shape-margin")
            return length_text(shape.margin);
        if (name == "shape-image-threshold")
            return js::number_to_utf8(std::round(static_cast<double>(shape.threshold) * 1e6) / 1e6);
        if (name == "shape-outside")
            return shape.shape ? css::clip_path_text(*shape.shape, css::ClipPath::Box::Margin, length_text) : image_text(shape.image);
    }
    if (name == "text-emphasis-color" || name == "text-emphasis") {
        std::string const color = color_text(style.text_emphasis_color.value_or(style.color));
        return name == "text-emphasis" ? *css::text_decor_property_text(style, "text-emphasis-style", false, length_text) + " " + color : color;
    }
    if (std::optional<std::string> const text = css::text_decor_property_text(style, name, false, length_text))
        return *text;
    if (std::optional<std::string> const text = css::overflow_property_text(style, name, false, length_text))
        return *text;
    if (name == "text-wrap-mode")
        return style.white_space == css::WhiteSpace::NoWrap || style.white_space == css::WhiteSpace::Pre ? "nowrap" : "wrap";
    if (name == "text-wrap-style" || name == "text-wrap") {
        static constexpr std::string_view words[] = { "auto", "balance", "pretty", "stable" };
        std::string const how(words[static_cast<std::size_t>(style.text_wrap_style)]);
        if (name == "text-wrap-style")
            return how;
        bool const wrap = style.white_space != css::WhiteSpace::NoWrap && style.white_space != css::WhiteSpace::Pre;
        if (how == "auto")
            return wrap ? "wrap" : "nowrap";
        return wrap ? how : "nowrap " + how;
    }
    if (name == "border-image" || name.starts_with("border-image-")) {
        css::BorderImage const initial;
        css::BorderImage const& image = style.border_image ? *style.border_image : initial;
        // The four sides in as few values as say them.
        auto const sides = [](std::array<css::BorderImage::Measure, 4> const& four) {
            std::array<std::string, 4> text;
            for (std::size_t i = 0; i < 4; ++i) {
                using Kind = css::BorderImage::Measure::Kind;
                text[i] = four[i].kind == Kind::Auto ? "auto"
                    : four[i].kind == Kind::Number   ? js::number_to_utf8(static_cast<double>(four[i].number))
                                                     : length_text(four[i].length);
            }
            std::size_t count = 4;
            if (text[3] == text[1])
                count = text[2] != text[0] ? 3 : text[1] != text[0] ? 2 : 1;
            std::string out = text[0];
            for (std::size_t i = 1; i < count; ++i)
                out += " " + text[i];
            return out;
        };
        static constexpr std::string_view ways[] = { "stretch", "repeat", "round", "space" };
        std::string const slice = sides(image.slice) + (image.fill ? " fill" : "");
        std::string repeat(ways[static_cast<std::size_t>(image.repeat_x)]);
        if (image.repeat_y != image.repeat_x)
            repeat += " " + std::string(ways[static_cast<std::size_t>(image.repeat_y)]);
        if (name == "border-image-source")
            return image_text(image.source);
        if (name == "border-image-slice")
            return slice;
        if (name == "border-image-width")
            return sides(image.width);
        if (name == "border-image-outset")
            return sides(image.outset);
        if (name == "border-image-repeat")
            return repeat;
        return image_text(image.source) + " " + slice + " / " + sides(image.width) + " / " + sides(image.outset) + " " + repeat;
    }
    if (name == "mix-blend-mode")
        return std::string(css::blend_mode_keywords[static_cast<std::size_t>(style.mix_blend)]);
    if (name == "accent-color")
        return style.accent_color.kind == css::ChosenColor::Kind::Auto ? "auto" : color_text(style.accent_color.value_or({}, style.color));
    if (name == "caret-color") {
        std::string text = color_text(style.caret_color.value_or(style.color, style.color));
        if (style.caret_text_color.kind != css::ChosenColor::Kind::Auto)
            text += " " + color_text(style.caret_text_color.value_or({}, style.color));
        return text;
    }
    if (name == "-webkit-text-fill-color")
        return color_text(style.text_ink());
    if (name == "-webkit-text-stroke-color")
        return color_text(style.text_stroke_ink());
    if (name == "-webkit-text-stroke-width")
        return length_text(css::LengthPercent::px(style.text_stroke_width));
    if (name == "-webkit-text-stroke")
        return length_text(css::LengthPercent::px(style.text_stroke_width)) + " " + color_text(style.text_stroke_ink());
    if (name.starts_with("scroll-") || name.starts_with("overscroll-")) {
        if (std::optional<std::string> const text = css::scroll_property_text(style, name, length_text))
            return *text;
    }
    if (name.starts_with("anchor-") || name.starts_with("position-")) {
        if (std::optional<std::string> const text = css::anchor_property_text(style, name, true))
            return *text;
    }
    if (name == "isolation")
        return style.isolate ? "isolate" : "auto";
    if (name == "perspective")
        return style.perspective ? px(*style.perspective) : "none";
    if (name == "will-change")
        return style.will_change ? *style.will_change : "auto";
    if (name == "contain") {
        // The shortest form (css-contain-2 §2): strict and content when the
        // bits are theirs, the words in the grammar's order otherwise.
        using S = css::ComputedStyle;
        std::uint8_t const all = S::contain_layout | S::contain_style | S::contain_paint;
        if (style.contain == 0)
            return "none";
        if (style.contain == (all | S::contain_size))
            return "strict";
        if (style.contain == all)
            return "content";
        std::string out;
        for (auto const& [bit, word] : { std::pair<std::uint8_t, char const*> { S::contain_size, "size" }, { S::contain_inline_size, "inline-size" },
                 { S::contain_layout, "layout" }, { S::contain_style, "style" }, { S::contain_paint, "paint" } }) {
            if ((style.contain & bit) != 0)
                out += (out.empty() ? "" : " ") + std::string(word);
        }
        return out;
    }
    if (name == "content-visibility") {
        using V = css::ComputedStyle::ContentVisibility;
        return style.content_visibility == V::Hidden ? "hidden" : style.content_visibility == V::Auto ? "auto" : "visible";
    }
    if (name.starts_with("contain-intrinsic-")) {
        auto const text = [](css::ComputedStyle::ContainIntrinsic const& size) {
            std::string const length = size.length ? px(*size.length) : "none";
            return size.automatic ? "auto " + length : length;
        };
        bool const vertical = css::is_vertical(style.writing_mode);
        std::string_view const axis = std::string_view(name).substr(18);
        if (axis == "width" || (axis == "inline-size" && !vertical) || (axis == "block-size" && vertical))
            return text(style.contain_intrinsic_width);
        if (axis == "height" || (axis == "block-size" && !vertical) || (axis == "inline-size" && vertical))
            return text(style.contain_intrinsic_height);
        if (axis == "size") {
            std::string const width = text(style.contain_intrinsic_width);
            std::string const height = text(style.contain_intrinsic_height);
            return width == height ? width : width + " " + height;
        }
    }
    if (name == "container-type" || name == "container-name" || name == "container") {
        using S = css::ComputedStyle;
        std::string type;
        if ((style.container_type & S::container_size) != 0)
            type = "size";
        else if ((style.container_type & S::container_inline_size) != 0)
            type = "inline-size";
        if ((style.container_type & S::container_scroll_state) != 0)
            type += type.empty() ? "scroll-state" : " scroll-state";
        if ((style.container_type & S::container_anchored) != 0)
            type += type.empty() ? "anchored" : " anchored";
        if (type.empty())
            type = "normal";
        std::string names;
        for (std::string const& each : style.container_names)
            names += (names.empty() ? "" : " ") + each;
        if (names.empty())
            names = "none";
        if (name == "container-type")
            return type;
        if (name == "container-name")
            return names;
        // The shortest form: the type is left out when it is the initial one.
        return type == "normal" ? names : names + " / " + type;
    }
    if (name == "cursor")
        return std::string(css::cursor_keywords[static_cast<std::size_t>(style.cursor)]);
    if (name == "user-select" || name == "-webkit-user-select") {
        static constexpr std::string_view words[] = { "auto", "text", "none", "contain", "all" };
        return std::string(words[static_cast<std::size_t>(style.user_select)]);
    }
    if (name == "content")
        return content_text(style.content, element);
    if (name.starts_with("scroll-timeline") || name.starts_with("view-timeline") || name == "timeline-scope" || name.starts_with("animation") || name.starts_with("transition"))
        return animation_property_text(style, name);
    if (name.starts_with("background-") && name != "background-color") {
        std::vector<css::BackgroundImage> const none_layer { css::BackgroundImage {} };
        std::vector<css::BackgroundImage> const& images = style.background_images ? *style.background_images : none_layer;
        std::size_t const layers = images.size();
        auto const of = [](auto const& pointer) {
            using List = std::remove_cvref_t<decltype(*pointer)>;
            return pointer ? *pointer : List {};
        };
        if (name == "background-image")
            return layers_text(layers, images, css::BackgroundImage {}, image_text);
        if (name == "background-repeat")
            return layers_text(layers, of(style.background_repeats), css::BackgroundRepeatPair {}, repeat_text);
        if (name == "background-position")
            return layers_text(layers, of(style.background_positions), css::BackgroundPosition {},
                [](css::BackgroundPosition const& p) { return length_text(p.x) + " " + length_text(p.y); });
        if (name == "background-size")
            return layers_text(layers, of(style.background_sizes), css::BackgroundSize {}, size_text);
        if (name == "background-origin")
            return layers_text(layers, of(style.background_origins), css::BackgroundBox::PaddingBox, box_text);
        if (name == "background-clip")
            return layers_text(layers, of(style.background_clips), css::BackgroundBox::BorderBox, box_text);
        if (name == "background-attachment")
            return layers_text(layers, of(style.background_attachments), css::BackgroundAttachment::Scroll, [](css::BackgroundAttachment how) {
                return std::string(how == css::BackgroundAttachment::Fixed ? "fixed" : how == css::BackgroundAttachment::Local ? "local" : "scroll");
            });
        if (name == "background-blend-mode")
            return layers_text(layers, of(style.background_blends), css::BlendMode::Normal,
                [](css::BlendMode mode) { return std::string(css::blend_mode_keywords[static_cast<std::size_t>(mode)]); });
    }
    if (name.starts_with("mask-") || name.starts_with("-webkit-mask-")) {
        bool const webkit = name.starts_with("-webkit-");
        std::string_view const bare = std::string_view(name).substr(webkit ? 8 : 0);
        css::Masks const initial;
        css::Masks const& masks = style.mask ? *style.mask : initial;
        std::size_t const layers = masks.images.size();
        if (bare == "mask-image")
            return layers_text(layers, masks.images, css::BackgroundImage {}, image_text);
        if (bare == "mask-mode")
            return layers_text(layers, masks.modes, css::MaskMode::MatchSource, [](css::MaskMode m) -> std::string {
                return m == css::MaskMode::Alpha ? "alpha" : m == css::MaskMode::Luminance ? "luminance" : "match-source";
            });
        if (bare == "mask-repeat")
            return layers_text(layers, masks.repeats, css::BackgroundRepeatPair {}, repeat_text);
        if (bare == "mask-position")
            return layers_text(layers, masks.positions, css::BackgroundPosition {},
                [](css::BackgroundPosition const& p) { return length_text(p.x) + " " + length_text(p.y); });
        if (bare == "mask-size")
            return layers_text(layers, masks.sizes, css::BackgroundSize {}, size_text);
        if (bare == "mask-origin")
            return layers_text(layers, masks.origins, css::MaskBox::BorderBox, mask_box_text);
        if (bare == "mask-clip")
            return layers_text(layers, masks.clips, css::MaskBox::BorderBox, mask_box_text);
        if (bare == "mask-composite")
            return layers_text(layers, masks.composites, css::MaskComposite::Add,
                [webkit](css::MaskComposite op) { return mask_composite_text(op, webkit); });
    }
    if (name == "mask" || name == "-webkit-mask") {
        // Each layer's parts in the shorthand's order, those at their initial
        // value left out (css-masking-1 §6.11): the reference, the position
        // with the size after a slash, the repeat, the origin and the clip
        // (one when they agree), the operator, the mode; none for a layer
        // with nothing to say.
        bool const webkit = name == "-webkit-mask";
        css::Masks const initial;
        css::Masks const& masks = style.mask ? *style.mask : initial;
        auto const pick = [](auto const& list, std::size_t i, auto fallback) {
            return list.empty() ? fallback : list[i % list.size()];
        };
        auto const at_origin = [](css::LengthPercent const& length) {
            return (length.kind == css::LengthPercent::Kind::Percent || length.kind == css::LengthPercent::Kind::Px)
                && length.value == 0;
        };
        std::string out;
        for (std::size_t i = 0; i < masks.images.size(); ++i) {
            std::vector<std::string> parts;
            css::BackgroundImage const& image = masks.images[i];
            if (!image.none())
                parts.push_back(image_text(image));
            css::BackgroundPosition const position = pick(masks.positions, i, css::BackgroundPosition {});
            css::BackgroundSize const size = pick(masks.sizes, i, css::BackgroundSize {});
            bool const sized = size.kind != css::BackgroundSize::Kind::Auto
                && !(size.kind == css::BackgroundSize::Kind::Lengths && size.width.is_auto() && size.height.is_auto());
            if (sized || !at_origin(position.x) || !at_origin(position.y)) {
                std::string place = length_text(position.x) + " " + length_text(position.y);
                if (sized)
                    place += " / " + size_text(size);
                parts.push_back(place);
            }
            css::BackgroundRepeatPair const repeat = pick(masks.repeats, i, css::BackgroundRepeatPair {});
            if (repeat.x != css::BackgroundRepeat::Repeat || repeat.y != css::BackgroundRepeat::Repeat)
                parts.push_back(repeat_text(repeat));
            css::MaskBox const origin = pick(masks.origins, i, css::MaskBox::BorderBox);
            css::MaskBox const clip = pick(masks.clips, i, css::MaskBox::BorderBox);
            if (origin == clip) {
                if (origin != css::MaskBox::BorderBox)
                    parts.push_back(mask_box_text(origin));
            } else if (origin == css::MaskBox::BorderBox && clip == css::MaskBox::NoClip) {
                parts.push_back("no-clip");
            } else {
                parts.push_back(mask_box_text(origin) + " " + mask_box_text(clip));
            }
            css::MaskComposite const op = pick(masks.composites, i, css::MaskComposite::Add);
            if (op != css::MaskComposite::Add)
                parts.push_back(mask_composite_text(op, webkit));
            css::MaskMode const mode = pick(masks.modes, i, css::MaskMode::MatchSource);
            if (!webkit && mode != css::MaskMode::MatchSource)
                parts.push_back(mode == css::MaskMode::Alpha ? "alpha" : "luminance");
            std::string layer;
            for (std::size_t p = 0; p < parts.size(); ++p)
                layer += (p ? " " : "") + parts[p];
            out += (i ? ", " : "") + (layer.empty() ? std::string("none") : layer);
        }
        return out;
    }
    if (name == "box-shadow" || name == "text-shadow") {
        bool const of_box = name == "box-shadow";
        std::shared_ptr<Shadows const> const& list = of_box ? style.box_shadow : style.text_shadow;
        if (!list || list->empty())
            return "none";
        std::string out;
        for (Shadow const& shadow : *list) {
            if (!out.empty())
                out += ", ";
            out += color_text(shadow.current_color ? style.color : shadow.color) + " " + px(shadow.x) + " " + px(shadow.y) + " "
                + px(shadow.blur);
            if (of_box) {
                out += " " + px(shadow.spread);
                if (shadow.inset)
                    out += " inset";
            }
        }
        return out;
    }
    return "";
}

// The longhands a computed style lists, in the alphabetical order the
// shipping engines list theirs in: what its length counts and item() names,
// before the custom properties in force.
constexpr std::string_view computed_longhands[] = {
    "accent-color", "align-content", "align-items", "align-self", "alignment-baseline", "anchor-name", "anchor-scope", "animation-composition", "animation-delay", "animation-direction",
    "animation-duration", "animation-fill-mode", "animation-iteration-count", "animation-name",
    "animation-play-state", "animation-range-end", "animation-range-start", "animation-timeline", "animation-timing-function", "appearance", "aspect-ratio",
    "backdrop-filter", "backface-visibility", "background-attachment", "background-blend-mode", "background-clip", "background-color", "background-image",
    "background-origin", "background-position", "background-repeat", "background-size", "baseline-shift", "baseline-source", "block-ellipsis", "block-size",
    "border-block-end-color", "border-block-end-style", "border-block-end-width", "border-block-start-color",
    "border-block-start-style", "border-block-start-width", "border-bottom-color", "border-bottom-left-radius",
    "border-bottom-right-radius", "border-bottom-style", "border-bottom-width", "border-collapse", "border-end-end-radius", "border-end-start-radius",
    "border-image-outset", "border-image-repeat", "border-image-slice", "border-image-source", "border-image-width",
    "border-inline-end-color", "border-inline-end-style", "border-inline-end-width", "border-inline-start-color",
    "border-inline-start-style", "border-inline-start-width", "border-left-color", "border-left-style",
    "border-left-width", "border-right-color", "border-right-style", "border-right-width", "border-spacing", "border-start-end-radius", "border-start-start-radius",
    "border-top-color", "border-top-left-radius", "border-top-right-radius", "border-top-style", "border-top-width",
    "bottom", "box-decoration-break", "box-shadow", "box-sizing", "break-after", "break-before", "break-inside", "caption-side",
    "caret-color", "clear", "clip", "clip-path", "clip-rule", "color", "color-interpolation", "color-interpolation-filters", "color-scheme", "column-count", "column-fill", "column-gap",
    "column-rule-color", "column-rule-style", "column-rule-width", "column-span", "column-width",
    "contain", "contain-intrinsic-block-size", "contain-intrinsic-height", "contain-intrinsic-inline-size",
    "contain-intrinsic-width", "container-name", "container-type", "content", "content-visibility", "continue",
    "counter-increment", "counter-reset", "counter-set", "cursor", "cx", "cy", "d", "direction", "display", "dominant-baseline", "empty-cells", "fill",
    "fill-opacity", "fill-rule", "filter", "flex-basis", "flex-direction", "flex-grow", "flex-shrink", "flex-wrap",
    "float", "flood-color", "flood-opacity", "flow-tolerance", "font-family", "font-feature-settings", "font-kerning", "font-language-override", "font-size",
    "font-stretch", "font-style", "font-synthesis-position", "font-synthesis-small-caps", "font-synthesis-style",
    "font-synthesis-weight", "font-variant-alternates", "font-variant-caps", "font-variant-east-asian",
    "font-variant-ligatures", "font-variant-numeric", "font-variant-position", "font-weight", "grid-auto-columns",
    "grid-auto-flow", "grid-auto-rows", "grid-column-end", "grid-column-start", "grid-lanes-direction", "grid-lanes-pack", "grid-row-end", "grid-row-start",
    "grid-template-areas", "grid-template-columns", "grid-template-rows", "height", "hyphenate-character", "hyphens",
    "image-orientation", "image-rendering", "image-resolution", "initial-letter", "inline-size", "inset-block-end", "inset-block-start", "inset-inline-end", "inset-inline-start", "interactivity",
    "isolation", "justify-content", "justify-items", "justify-self", "left", "letter-spacing", "lighting-color", "line-break",
    "line-fit-edge", "line-height", "list-style-image", "list-style-position", "list-style-type", "margin-block-end",
    "margin-block-start", "margin-bottom", "margin-inline-end", "margin-inline-start", "margin-left", "margin-right",
    "margin-top", "marker-end", "marker-mid", "marker-start", "mask-clip", "mask-composite", "mask-image", "mask-mode", "mask-origin", "mask-position",
    "mask-repeat", "mask-size", "max-block-size", "max-height", "max-inline-size", "max-lines", "max-width", "min-block-size",
    "min-height", "min-inline-size", "min-width", "mix-blend-mode", "object-fit", "object-position", "object-view-box", "opacity", "order",
    "orphans", "outline-color", "outline-offset", "outline-style", "outline-width", "overflow-block",
    "overflow-clip-margin-block-end", "overflow-clip-margin-block-start", "overflow-clip-margin-bottom", "overflow-clip-margin-inline-end",
    "overflow-clip-margin-inline-start", "overflow-clip-margin-left", "overflow-clip-margin-right", "overflow-clip-margin-top",
    "overflow-inline", "overflow-wrap", "overflow-x", "overflow-y", "overlay",
    "overscroll-behavior-block", "overscroll-behavior-inline", "overscroll-behavior-x", "overscroll-behavior-y",
    "padding-block-end", "padding-block-start", "padding-bottom", "padding-inline-end", "padding-inline-start",
    "padding-left", "padding-right", "padding-top", "paint-order", "perspective", "perspective-origin", "pointer-events",
    "position", "position-anchor", "position-area", "position-try-fallbacks", "position-try-order", "position-visibility", "quotes", "r", "right", "rotate", "row-gap", "ruby-align", "ruby-merge", "ruby-overhang", "ruby-position", "rx", "ry", "scale", "scroll-axis-lock", "scroll-behavior",
    "scroll-margin-block-end", "scroll-margin-block-start", "scroll-margin-bottom", "scroll-margin-inline-end",
    "scroll-margin-inline-start", "scroll-margin-left", "scroll-margin-right", "scroll-margin-top", "scroll-marker-group", "scroll-padding-block-end",
    "scroll-padding-block-start", "scroll-padding-bottom", "scroll-padding-inline-end", "scroll-padding-inline-start",
    "scroll-padding-left", "scroll-padding-right", "scroll-padding-top", "scroll-snap-align", "scroll-snap-stop",
    "scroll-snap-type", "scroll-target-group", "scroll-timeline-axis", "scroll-timeline-name", "scrollbar-gutter", "shape-image-threshold", "shape-margin", "shape-outside", "shape-rendering", "stop-color", "stop-opacity", "stroke",
    "stroke-dasharray", "stroke-dashoffset", "stroke-linecap", "stroke-linejoin", "stroke-miterlimit",
    "stroke-opacity", "stroke-width", "table-layout", "text-align", "text-align-last", "text-anchor", "text-box-edge", "text-box-trim", "text-decoration-color",
    "text-decoration-inset", "text-decoration-line", "text-decoration-skip-ink", "text-decoration-skip-spaces", "text-decoration-style", "text-decoration-thickness",
    "text-emphasis-color", "text-emphasis-position", "text-emphasis-style", "text-indent", "text-justify", "text-orientation", "text-overflow", "text-rendering", "text-shadow", "text-transform",
    "text-underline-offset", "text-underline-position", "text-wrap-mode", "text-wrap-style", "timeline-scope", "top", "transform", "transform-box", "transform-origin",
    "transform-style", "transition-behavior", "transition-delay", "transition-duration", "transition-property",
    "transition-timing-function", "translate", "unicode-bidi", "user-select", "vector-effect", "view-timeline-axis", "view-timeline-inset", "view-timeline-name", "visibility",
    "white-space", "widows", "width", "will-change", "word-break", "word-spacing", "writing-mode", "x", "y", "z-index", "-webkit-text-fill-color", "-webkit-text-stroke-color",
    "-webkit-text-stroke-width" };

std::vector<std::string_view> const& all_longhands()
{
    static std::vector<std::string_view> const names = [] {
        std::vector<std::string_view> list;
        for (std::string_view const name : computed_longhands) {
            // (overlay is the browser's own: no declaration sets it.)
            if (name != "direction" && name != "unicode-bidi" && name != "overlay")
                list.push_back(name);
        }
        return list;
    }();
    return names;
}

// Whether getComputedStyle's second argument leaves a style to answer
// (CSSOM §9.1): one that does not start with a colon is ignored, so the
// element's own style is the answer; one that does must be a pseudo-element
// selector naming a pseudo-element the engine knows — the legacy four with
// one colon, the rest with two, and the functional ones with one identifier
// inside, written as CSS tokenizes it (spaces inside, escapes, a closing
// parenthesis the end of the text may stand in for). Prefixed names, an
// argument a name does not take and anything after the selector fail.
// `named` is given the pseudo-element's name, lower case, when there is one.
bool computed_style_pseudo_ok(std::string_view text, std::string* named = nullptr)
{
    if (text.empty() || text.front() != ':')
        return true;
    std::size_t at = 0;
    auto const ident = [&](std::string& out) {
        out.clear();
        while (at < text.size()) {
            unsigned char const c = static_cast<unsigned char>(text[at]);
            if (c == '\\' && at + 1 < text.size() && text[at + 1] != '\n') {
                ++at;
                std::size_t digits = 0;
                unsigned code = 0;
                while (at < text.size() && digits < 6 && std::isxdigit(static_cast<unsigned char>(text[at]))) {
                    char const h = text[at];
                    code = code * 16 + static_cast<unsigned>(h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
                    ++at;
                    ++digits;
                }
                if (digits == 0) {
                    out += text[at++];
                } else {
                    if (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n'))
                        ++at;
                    out += code < 0x80 ? static_cast<char>(code) : '?';
                }
            } else if (std::isalnum(c) || c == '-' || c == '_' || c >= 0x80) {
                out += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
                ++at;
            } else {
                break;
            }
        }
        // A digit, or a hyphen and a digit, cannot start an identifier.
        return !out.empty() && !std::isdigit(static_cast<unsigned char>(out[0]))
            && !(out[0] == '-' && out.size() > 1 && std::isdigit(static_cast<unsigned char>(out[1]))) && out != "-";
    };
    auto const spaces = [&] {
        while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n' || text[at] == '\r' || text[at] == '\f'))
            ++at;
    };
    bool const two = text.size() > 1 && text[1] == ':';
    at = two ? 2 : 1;
    std::string name;
    if (!ident(name))
        return false;
    if (named)
        *named = name;
    if (!two)
        return at == text.size() && (name == "before" || name == "after" || name == "first-line" || name == "first-letter");
    static constexpr std::string_view plain[] = { "before", "after", "marker", "placeholder", "first-line", "first-letter",
        "selection", "backdrop", "file-selector-button", "target-text", "spelling-error", "grammar-error" };
    static constexpr std::string_view functional[] = { "highlight", "picker", "view-transition-group",
        "view-transition-image-pair", "view-transition-old", "view-transition-new" };
    if (at == text.size())
        return std::find(std::begin(plain), std::end(plain), name) != std::end(plain);
    if (text[at] != '(' || std::find(std::begin(functional), std::end(functional), name) == std::end(functional))
        return false;
    ++at;
    spaces();
    std::string argument;
    if (!ident(argument))
        return false;
    spaces();
    if (at < text.size()) {
        if (text[at] != ')')
            return false;
        ++at;
    }
    if (at != text.size())
        return false;
    return name != "picker" || argument == "select";
}

// The style a computed declaration reads: the element's own, or that of the
// pseudo-element it was made for, held in `held`. Null when there is none —
// an element outside the document or the flat tree.
css::ComputedStyle const* declared_style(Realm::Internals& in, StyleDeclarationObject const& style,
    std::optional<css::ComputedStyle>& held)
{
    if (!style.element() || !in.hooks.computed_style)
        return nullptr;
    css::ComputedStyle const* const own = in.hooks.computed_style(*style.element());
    if (!own || style.pseudo.empty())
        return own;
    // A ::before or ::after that generates a box: its style as the page's
    // own resolution gave it, its animations' values in it.
    if (own->generated) {
        if (style.pseudo == "before" && own->generated->before)
            held = own->generated->before->style;
        else if (style.pseudo == "after" && own->generated->after)
            held = own->generated->after->style;
        else if (style.pseudo == "backdrop" && own->generated->backdrop)
            held = own->generated->backdrop->style;
        if (held)
            return &*held;
    }
    held = in.hooks.computed_pseudo_style ? in.hooks.computed_pseudo_style(*style.element(), style.pseudo) : std::nullopt;
    return held ? &*held : nullptr;
}

// What a computed style's length counts and item() names: the longhands,
// then the custom properties the element sees.
std::vector<std::string> computed_names(Realm::Internals& in, StyleDeclarationObject const& style)
{
    // No style at all — an element outside the document or the flat tree,
    // a pseudo-element that is not one — lists nothing, as its every
    // property reads "" (CSSOM §9: the declarations are empty).
    std::optional<css::ComputedStyle> held;
    css::ComputedStyle const* const computed = declared_style(in, style, held);
    if (!computed)
        return {};
    std::vector<std::string> names(std::begin(computed_longhands), std::end(computed_longhands));
    if (computed->custom) {
        std::vector<std::string> custom;
        custom_property_names(*computed->custom, custom);
        std::sort(custom.begin(), custom.end());
        names.insert(names.end(), custom.begin(), custom.end());
    }
    return names;
}

// --- Token lists ----------------------------------------------------------------------

std::optional<TokenListObject*> this_token_list(js::Interpreter& interpreter, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* list = dynamic_cast<TokenListObject*>(this_value.as_object()))
            return list;
    }
    return interpreter.throw_type_error("Illegal invocation");
}

std::vector<std::string> tokens_of(TokenListObject const& list)
{
    dom::Element const* const element = list.element();
    if (!element)
        return {}; // its document is gone with a frame
    std::vector<std::string> tokens = split_tokens(attribute_or_empty(*element, list.attribute));
    // The ordered set: duplicates dropped.
    std::vector<std::string> unique;
    for (std::string& token : tokens) {
        if (std::find(unique.begin(), unique.end(), token) == unique.end())
            unique.push_back(std::move(token));
    }
    return unique;
}

void write_tokens(TokenListObject const& list, std::vector<std::string> const& tokens)
{
    if (dom::Element* const element = list.element())
        set_attribute(list.internals(), *element, list.attribute, join_tokens(tokens));
}

// A token argument must be non-empty and hold no whitespace (§7.1).
std::optional<std::string> token_argument(Realm::Internals& in, js::Value const& value)
{
    std::optional<std::string> token = in.to_utf8(value);
    if (!token)
        return std::nullopt;
    if (token->empty()) {
        in.throw_dom_exception("SyntaxError", "The token provided must not be empty.");
        return std::nullopt;
    }
    for (char const c : *token) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r') {
            in.throw_dom_exception("InvalidCharacterError", "The token provided ('" + *token + "') contains HTML space characters, which are not valid in tokens.");
            return std::nullopt;
        }
    }
    return token;
}

std::optional<StyleDeclarationObject*> this_style(js::Interpreter& interpreter, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* style = dynamic_cast<StyleDeclarationObject*>(this_value.as_object()))
            return style;
    }
    return interpreter.throw_type_error("Illegal invocation");
}

// The dataset's camelCase name for a data-* attribute, and back.
std::string dataset_name(std::string_view attribute)
{
    std::string out;
    bool upper = false;
    for (char const c : attribute.substr(5)) {
        if (c == '-') {
            upper = true;
            continue;
        }
        out += upper && c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
        upper = false;
    }
    return out;
}

std::string dataset_attribute(std::string_view name)
{
    std::string out = "data-";
    for (char const c : name) {
        if (c >= 'A' && c <= 'Z') {
            out += '-';
            out += static_cast<char>(c - 'A' + 'a');
        } else {
            out += c;
        }
    }
    return out;
}

} // namespace

// --- TokenListObject --------------------------------------------------------------------

std::optional<js::PropertyDescriptor> TokenListObject::get_own_property(js::PropertyKey const& key) const
{
    if (key.is_index()) {
        js::Heap::NoCollect const guard(*heap()); // a fresh string the caller has not rooted yet
        std::vector<std::string> const tokens = tokens_of(*this);
        if (key.as_index() < tokens.size())
            return js::PropertyDescriptor::data(js::Value::string(heap()->string(tokens[key.as_index()])), js::Enumerable);
        return std::nullopt;
    }
    return Object::get_own_property(key);
}

std::optional<js::Value> TokenListObject::get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver)
{
    if (key.is_index()) {
        std::vector<std::string> const tokens = tokens_of(*this);
        if (key.as_index() < tokens.size())
            return js::Value::string(interpreter.string(tokens[key.as_index()]));
        return js::Value::undefined();
    }
    return Object::get(interpreter, key, receiver);
}

// --- StyleDeclarationObject -----------------------------------------------------------------

// Whether a name is one of a CSSStyleDeclaration's attributes (CSSOM
// §6.7.1): the camel-cased attribute of each property the engine supports,
// the webkit-cased one of each -webkit- property, and the dashed one of each
// property whose name has a dash. Supported means what CSS.supports says, so
// the two never disagree.
static bool names_style_attribute(std::string_view key)
{
    if (key.empty() || key.starts_with("--"))
        return false;
    bool const dashed = key.find('-') != std::string_view::npos;
    std::string const property = dashed ? std::string(key) : css_property_name(key);
    if (property.find_first_not_of("abcdefghijklmnopqrstuvwxyz-") != std::string::npos)
        return false;
    // A capital first letter is the webkit-cased spelling, which only the
    // -webkit- properties have.
    if (key[0] >= 'A' && key[0] <= 'Z' && !property.starts_with("-webkit-"))
        return false;
    // The engine's properties do not change while it runs, so each name is
    // parsed once; the answer is kept per thread, as the parser's own probe is.
    // A script can ask after any number of names that are none, so the store
    // is emptied when it outgrows every name the engine has several times
    // over, and a page probing made-up names cannot grow it without end.
    thread_local std::unordered_map<std::string, bool> known;
    auto const found = known.find(property);
    if (found != known.end())
        return found->second;
    bool const supported = css::supports_condition_text_matches(property + ": inherit");
    constexpr std::size_t most_names = 4096;
    if (known.size() >= most_names)
        known.clear();
    known.emplace(property, supported);
    return supported;
}

bool StyleDeclarationObject::ordinary_property(js::PropertyKey const& key) const
{
    if (ElementBackedObject::get_own_property(key))
        return true;
    return prototype() && prototype()->has_property(key);
}

std::string StyleDeclarationObject::value_of(std::string const& name) const
{
    if (!element() && !store)
        return {};
    Realm::Internals& in = internals();
    if (computed) {
        // A pseudo-element's style is a copy held here, so laying the page
        // out for its box frees nothing it reads.
        std::optional<css::ComputedStyle> held;
        css::ComputedStyle const* style = declared_style(in, *this, held);
        return style ? computed_property(in, *element(), *style, name, true, pseudo) : std::string();
    }
    return declaration_value(*this, name);
}

std::optional<bool> StyleDeclarationObject::write(std::string const& name, js::Value const& value)
{
    Realm::Internals& in = internals();
    if (!writable()) {
        in.throw_dom_exception("NoModificationAllowedError", "These styles are computed, and therefore the '" + name + "' property is read-only.");
        return std::nullopt;
    }
    std::optional<std::string> const text = value.is_null() ? std::optional<std::string>("") : in.to_utf8(value);
    if (!text)
        return std::nullopt;
    set_declaration(in, *this, name, *text, false);
    return true;
}

// --- StyleDeclarationPrototype --------------------------------------------------------------

std::optional<js::PropertyDescriptor> StyleDeclarationPrototype::get_own_property(js::PropertyKey const& key) const
{
    if (std::optional<js::PropertyDescriptor> own = Object::get_own_property(key))
        return own;
    if (!key.is_atom())
        return std::nullopt;
    std::string const spelled = key.as_atom()->to_utf8();
    if (settled.contains(spelled) || !names_style_attribute(spelled))
        return std::nullopt;
    if (position_try && !css::position_try_property(css_property_name(spelled)))
        return std::nullopt;
    // Settled first: the pair's own definition must not come back here.
    settled.insert(spelled);
    std::string const name = css_property_name(spelled);
    // An attribute of the prototype: enumerable and configurable (WebIDL
    // §3.7.6). The pair is made on a lookup the caller has not rooted
    // around, so nothing is collected while it is.
    js::Heap::NoCollect const guard(interpreter->heap());
    define_attribute(
        *interpreter, *const_cast<StyleDeclarationPrototype*>(this), spelled,
        [name](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
            if (!s)
                return std::nullopt;
            if ((*s)->position_try && !css::position_try_property(name))
                return js::Value::undefined();
            return (*s)->internals().string((*s)->value_of(name));
        },
        [name](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
            if (s && (*s)->position_try && !css::position_try_property(name))
                return js::Value::undefined();
            if (!s || !(*s)->write(name, js::argument(args, 0)))
                return std::nullopt;
            return js::Value::undefined();
        });
    return Object::get_own_property(key);
}

// A script redefining or deleting an attribute finds it there first, as it
// would on a browser's prototype; once made it is not made again, so a
// deleted one stays deleted.
bool StyleDeclarationPrototype::define_own_property(js::PropertyKey const& key, js::PropertyDescriptor const& descriptor)
{
    static_cast<void>(get_own_property(key));
    return Object::define_own_property(key, descriptor);
}

bool StyleDeclarationPrototype::delete_property(js::PropertyKey const& key)
{
    static_cast<void>(get_own_property(key));
    return Object::delete_property(key);
}

std::optional<js::PropertyDescriptor> StyleDeclarationObject::get_own_property(js::PropertyKey const& key) const
{
    if (key.is_index() && (element() || store)) {
        js::Heap::NoCollect const guard(*heap()); // a fresh string the caller has not rooted yet
        if (!computed) {
            std::shared_ptr<HeldBlock const> const block = held_block_of(*this);
            if (key.as_index() < block->longhands.size())
                return js::PropertyDescriptor::data(js::Value::string(heap()->string(block->longhands[key.as_index()].name)), js::Enumerable);
            return std::nullopt;
        }
        std::vector<std::string> const names = computed_names(internals(), *this);
        if (key.as_index() < names.size())
            return js::PropertyDescriptor::data(js::Value::string(heap()->string(names[key.as_index()])), js::Enumerable);
        return std::nullopt;
    }
    return ElementBackedObject::get_own_property(key);
}

std::optional<js::Value> StyleDeclarationObject::get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver)
{
    // The indexed getter: what item() names, undefined past the end.
    if (key.is_index() && (element() || store)) {
        std::size_t const index = key.as_index();
        Realm::Internals& in = internals();
        if (computed) {
            // The longhands come first and are the same for every element.
            if (index < std::size(computed_longhands)) {
                std::optional<css::ComputedStyle> held;
                if (!declared_style(in, *this, held))
                    return js::Value::undefined();
                return in.string(computed_longhands[index]);
            }
            std::vector<std::string> const names = computed_names(in, *this);
            return index < names.size() ? in.string(names[index]) : js::Value::undefined();
        }
        if (writable()) {
            std::shared_ptr<HeldBlock const> const block = held_block_of(*this);
            return index < block->longhands.size() ? in.string(block->longhands[index].name) : js::Value::undefined();
        }
    }
    if (!key.is_atom() || ordinary_property(key))
        return Object::get(interpreter, key, receiver);
    std::string const name = css_property_name(key.as_atom()->to_utf8());
    if (name.empty() || name.starts_with("_") || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz-") != std::string::npos)
        return js::Value::undefined();
    if (position_try && !css::position_try_property(name))
        return js::Value::undefined();
    return internals().string(value_of(name));
}

std::optional<bool> StyleDeclarationObject::set(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& value, js::Value const& receiver)
{
    if (!key.is_atom() || ordinary_property(key))
        return Object::set(interpreter, key, value, receiver);
    std::string const name = css_property_name(key.as_atom()->to_utf8());
    if (name.find_first_not_of("abcdefghijklmnopqrstuvwxyz-") != std::string::npos)
        return Object::set(interpreter, key, value, receiver);
    if (position_try && !css::position_try_property(name))
        return true;
    return write(name, value);
}

// --- DatasetObject -------------------------------------------------------------------------

std::optional<js::PropertyDescriptor> DatasetObject::get_own_property(js::PropertyKey const& key) const
{
    if (key.is_atom() && element()) {
        js::Heap::NoCollect const guard(*heap()); // a fresh string the caller has not rooted yet
        std::string const attribute = dataset_attribute(key.as_atom()->to_utf8());
        if (dom::Attr const* found = element()->find_attribute(attribute))
            return js::PropertyDescriptor::data(js::Value::string(heap()->string(found->value)), js::default_attributes);
    }
    return Object::get_own_property(key);
}

std::optional<js::Value> DatasetObject::get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver)
{
    if (key.is_atom() && element()) {
        std::string const attribute = dataset_attribute(key.as_atom()->to_utf8());
        if (dom::Attr const* found = element()->find_attribute(attribute))
            return js::Value::string(interpreter.string(found->value));
    }
    return Object::get(interpreter, key, receiver);
}

std::optional<bool> DatasetObject::set(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& value, js::Value const& receiver)
{
    if (!key.is_atom())
        return Object::set(interpreter, key, value, receiver);
    dom::Element* const target = element();
    if (!target)
        return interpreter.throw_type_error("Illegal invocation");
    Realm::Internals& in = internals();
    std::optional<std::string> text = in.to_utf8(value);
    if (!text)
        return std::nullopt;
    set_attribute(in, *target, dataset_attribute(key.as_atom()->to_utf8()), std::move(*text));
    return true;
}

bool DatasetObject::delete_property(js::PropertyKey const& key)
{
    if (key.is_atom()) {
        if (dom::Element* const target = element())
            remove_attribute(internals(), *target, dataset_attribute(key.as_atom()->to_utf8()));
        return true;
    }
    return Object::delete_property(key);
}

std::vector<js::PropertyKey> DatasetObject::own_keys() const
{
    std::vector<js::PropertyKey> keys;
    if (!element())
        return keys;
    for (dom::Attr const& attribute : element()->attributes()) {
        if (attribute.local_name.starts_with("data-") && attribute.prefix.empty())
            keys.push_back(heap()->key(dataset_name(attribute.local_name)));
    }
    return keys;
}

// --- Factories -------------------------------------------------------------------------------

// Each is made over the element's wrapper, rooted while the object is made.
js::Value make_token_list(Realm::Internals& in, dom::Element& element, std::string attribute)
{
    js::Interpreter::Roots const roots(in.interpreter);
    NodeWrapper& wrapper = wrapper_for(in, element);
    in.interpreter.root(js::Value::object(&wrapper));
    TokenListObject* list = in.interpreter.heap().allocate<TokenListObject>(in.prototype("DOMTokenList"), wrapper, std::move(attribute));
    return js::Value::object(list);
}

js::Value make_style_declaration(Realm::Internals& in, dom::Element* element, bool computed)
{
    js::Interpreter::Roots const roots(in.interpreter);
    NodeWrapper* const wrapper = element ? &wrapper_for(in, *element) : nullptr;
    if (wrapper)
        in.interpreter.root(js::Value::object(wrapper));
    StyleDeclarationObject* style = in.interpreter.heap().allocate<StyleDeclarationObject>(in.prototype("CSSStyleDeclaration"), *in.realm_record, wrapper, computed);
    return js::Value::object(style);
}

js::Value make_dataset(Realm::Internals& in, dom::Element& element)
{
    js::Interpreter::Roots const roots(in.interpreter);
    NodeWrapper& wrapper = wrapper_for(in, element);
    in.interpreter.root(js::Value::object(&wrapper));
    DatasetObject* dataset = in.interpreter.heap().allocate<DatasetObject>(in.prototype("DOMStringMap"), wrapper);
    return js::Value::object(dataset);
}

// --- install_style -------------------------------------------------------------------------------

void install_style(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());

    // DOMTokenList.
    js::Object* token_list = define_interface(in, "DOMTokenList", nullptr);
    define_getter(in, *token_list, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
        if (!list)
            return std::nullopt;
        return js::Value::number(static_cast<double>(tokens_of(**list).size()));
    });
    define_getter(
        in, *token_list, "value",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
            if (!list)
                return std::nullopt;
            dom::Element const* const element = (*list)->element();
            return internals_of(interp).string(element ? attribute_or_empty(*element, (*list)->attribute) : "");
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
            if (!list)
                return std::nullopt;
            std::optional<std::string> text = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            if (dom::Element* const element = (*list)->element())
                set_attribute((*list)->internals(), *element, (*list)->attribute, std::move(*text));
            return js::Value::undefined();
        });
    define_operation(interpreter, *token_list, "toString", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
        if (!list)
            return std::nullopt;
        dom::Element const* const element = (*list)->element();
        return internals_of(interp).string(element ? attribute_or_empty(*element, (*list)->attribute) : "");
    });
    define_operation(interpreter, *token_list, "item", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
        if (!list)
            return std::nullopt;
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        std::vector<std::string> const tokens = tokens_of(**list);
        if (*index < 0 || *index >= static_cast<double>(tokens.size()))
            return js::Value::null();
        return internals_of(interp).string(tokens[static_cast<std::size_t>(*index)]);
    });
    define_operation(interpreter, *token_list, "contains", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
        if (!list)
            return std::nullopt;
        std::optional<std::string> const token = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!token)
            return std::nullopt;
        std::vector<std::string> const tokens = tokens_of(**list);
        return js::Value::boolean(std::find(tokens.begin(), tokens.end(), *token) != tokens.end());
    });
    define_operation(interpreter, *token_list, "add", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
        if (!list)
            return std::nullopt;
        std::vector<std::string> tokens = tokens_of(**list);
        for (js::Value const& argument : args) {
            std::optional<std::string> token = token_argument(internals_of(interp), argument);
            if (!token)
                return std::nullopt;
            if (std::find(tokens.begin(), tokens.end(), *token) == tokens.end())
                tokens.push_back(std::move(*token));
        }
        write_tokens(**list, tokens);
        return js::Value::undefined();
    });
    define_operation(interpreter, *token_list, "remove", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
        if (!list)
            return std::nullopt;
        std::vector<std::string> tokens = tokens_of(**list);
        for (js::Value const& argument : args) {
            std::optional<std::string> const token = token_argument(internals_of(interp), argument);
            if (!token)
                return std::nullopt;
            tokens.erase(std::remove(tokens.begin(), tokens.end(), *token), tokens.end());
        }
        write_tokens(**list, tokens);
        return js::Value::undefined();
    });
    define_operation(interpreter, *token_list, "toggle", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
        if (!list)
            return std::nullopt;
        std::optional<std::string> const token = token_argument(internals_of(interp), js::argument(args, 0));
        if (!token)
            return std::nullopt;
        std::vector<std::string> tokens = tokens_of(**list);
        bool const present = std::find(tokens.begin(), tokens.end(), *token) != tokens.end();
        js::Value const force = js::argument(args, 1);
        bool const want = force.is_undefined() ? !present : js::Interpreter::to_boolean(force);
        if (want && !present)
            tokens.push_back(*token);
        else if (!want && present)
            tokens.erase(std::remove(tokens.begin(), tokens.end(), *token), tokens.end());
        if (want != present)
            write_tokens(**list, tokens);
        return js::Value::boolean(want);
    });
    define_operation(interpreter, *token_list, "replace", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<TokenListObject*> const list = this_token_list(interp, this_value);
        if (!list)
            return std::nullopt;
        std::optional<std::string> const token = token_argument(internals_of(interp), js::argument(args, 0));
        std::optional<std::string> const replacement = token_argument(internals_of(interp), js::argument(args, 1));
        if (!token || !replacement)
            return std::nullopt;
        std::vector<std::string> tokens = tokens_of(**list);
        auto const it = std::find(tokens.begin(), tokens.end(), *token);
        if (it == tokens.end())
            return js::Value::boolean(false);
        if (std::find(tokens.begin(), tokens.end(), *replacement) != tokens.end())
            tokens.erase(it);
        else
            *it = *replacement;
        write_tokens(**list, tokens);
        return js::Value::boolean(true);
    });
    define_operation(interpreter, *token_list, "supports", 1, [](js::Interpreter&, js::Value const&, Args) -> Native { return js::Value::boolean(true); });
    // A value iterator's entries, keys, values, forEach and @@iterator are
    // the Array prototype's own functions (WebIDL §3.7.10.1): generic over
    // the list's length and indices, and so answering any array-like.
    {
        js::Object* const array_prototype = interpreter.intrinsics().array_prototype;
        for (std::string_view const name : { "entries", "keys", "values" }) {
            if (std::optional<js::PropertyDescriptor> const own = array_prototype->get_own_property(interpreter.key(name)); own && own->value)
                token_list->put(interpreter.key(name), *own->value, js::Writable | js::Enumerable | js::Configurable);
        }
        // (forEach is written in script, which runs at the first use of
        // one of its methods: the same function then, not made now.)
        token_list->put_lazy_value(interpreter.key("forEach"), js::array_method_in_script, *interpreter.current_realm(),
            js::Writable | js::Enumerable | js::Configurable);
        if (std::optional<js::PropertyDescriptor> const values = array_prototype->get_own_property(interpreter.key("values")); values && values->value)
            token_list->put(js::PropertyKey::symbol(interpreter.atoms().symbol_iterator), *values->value, js::Writable | js::Configurable);
    }

    // CSSStyleDeclaration.
    js::Object* style = define_interface_with(in, "CSSStyleDeclaration",
        *interpreter.heap().allocate<StyleDeclarationPrototype>(interpreter.current_realm()->intrinsics.object_prototype, interpreter));
    {
        auto* const descriptors = interpreter.heap().allocate<StyleDeclarationPrototype>(style, interpreter);
        descriptors->position_try = true;
        define_interface_with(in, "CSSPositionTryDescriptors", *descriptors);
    }
    define_getter(
        in, *style, "cssText",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
            if (!s)
                return std::nullopt;
            if (!(*s)->writable())
                return internals_of(interp).string("");
            return internals_of(interp).string(block_text(declarations_of(**s)));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
            if (!s)
                return std::nullopt;
            Realm::Internals& internals = internals_of(interp);
            if (!(*s)->writable())
                return internals.throw_dom_exception("NoModificationAllowedError", "These styles are computed, and therefore read-only.");
            std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            write_declarations(internals, **s, valid_declarations(*text));
            return js::Value::undefined();
        });
    // An indexed getter makes the interface iterable, with the array's own
    // values() (WebIDL §3.7.9).
    if (std::optional<js::PropertyDescriptor> const values
        = interpreter.intrinsics().array_prototype->get_own_property(interpreter.key("values")); values && values->value)
        style->put(js::PropertyKey::symbol(interpreter.atoms().symbol_iterator), *values->value, js::Writable | js::Configurable);
    define_getter(in, *style, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
        if (!s)
            return std::nullopt;
        if ((*s)->computed && (*s)->element())
            return js::Value::number(static_cast<double>(computed_names(internals_of(interp), **s).size()));
        if (!(*s)->writable())
            return js::Value::number(0);
        return js::Value::number(static_cast<double>(held_block_of(**s)->longhands.size()));
    });
    define_getter(in, *style, "parentRule", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
        if (!s)
            return std::nullopt;
        return (*s)->owner_rule ? js::Value::object((*s)->owner_rule) : js::Value::null();
    });
    define_operation(interpreter, *style, "item", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
        if (!s)
            return std::nullopt;
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        if ((*s)->computed && (*s)->element()) {
            std::vector<std::string> const names = computed_names(internals_of(interp), **s);
            if (*index < 0 || *index >= static_cast<double>(names.size()))
                return internals_of(interp).string("");
            return internals_of(interp).string(names[static_cast<std::size_t>(*index)]);
        }
        if (!(*s)->writable())
            return internals_of(interp).string("");
        std::shared_ptr<HeldBlock const> const block = held_block_of(**s);
        if (*index < 0 || *index >= static_cast<double>(block->longhands.size()))
            return internals_of(interp).string("");
        return internals_of(interp).string(block->longhands[static_cast<std::size_t>(*index)].name);
    });
    define_operation(interpreter, *style, "getPropertyValue", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
        if (!s)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        if (!(*s)->element() && !(*s)->store)
            return internals.string("");
        if ((*s)->computed) {
            std::optional<css::ComputedStyle> held;
            css::ComputedStyle const* computed = declared_style(internals, **s, held);
            // A custom property's name is case-sensitive; every other one is not.
            std::string const asked = name->starts_with("--") ? *name : ascii_lower(*name);
            return internals.string(computed ? computed_property(internals, *(*s)->element(), *computed, asked, true, (*s)->pseudo) : "");
        }
        return internals.string(declaration_value(**s, *name));
    });
    define_operation(interpreter, *style, "getPropertyPriority", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
        if (!s)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        if (!(*s)->writable())
            return internals.string("");
        return internals.string(declaration_important(**s, *name) ? "important" : "");
    });
    define_operation(interpreter, *style, "setProperty", 2, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
        if (!s)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        if (!(*s)->writable())
            return internals.throw_dom_exception("NoModificationAllowedError", "These styles are computed, and therefore read-only.");
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        js::Value const value_argument = js::argument(args, 1);
        std::optional<std::string> const value = value_argument.is_null() ? std::optional<std::string>("") : internals.to_utf8(value_argument);
        std::optional<std::string> const priority = js::argument(args, 2).is_undefined() ? std::optional<std::string>("") : internals.to_utf8(js::argument(args, 2));
        if (!name || !value || !priority)
            return std::nullopt;
        set_declaration(internals, **s, *name, *value, ascii_lower(*priority) == "important");
        return js::Value::undefined();
    });
    define_operation(interpreter, *style, "removeProperty", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<StyleDeclarationObject*> const s = this_style(interp, this_value);
        if (!s)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        if (!(*s)->writable())
            return internals.throw_dom_exception("NoModificationAllowedError", "These styles are computed, and therefore read-only.");
        std::optional<std::string> const name = internals.to_utf8(js::argument(args, 0));
        if (!name)
            return std::nullopt;
        std::string const previous = declaration_value(**s, *name);
        set_declaration(internals, **s, *name, "", false);
        return internals.string(previous);
    });

    define_interface(in, "DOMStringMap", nullptr);

    // getComputedStyle on the window.
    define_operation(interpreter, *interpreter.global(), "getComputedStyle", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        dom::Node* node = internals.realm.node_of(js::argument(args, 0));
        if (!node || !node->is_element())
            return interp.throw_type_error("Failed to execute 'getComputedStyle' on 'Window': parameter 1 is not of type 'Element'.");
        // A pseudo-element named that is not one gives a style with nothing
        // in it (CSSOM §9.1); one that is gives that pseudo-element's.
        std::string name;
        if (args.size() > 1 && !args[1].is_nullish()) {
            std::optional<std::string> const pseudo = internals.to_utf8(args[1]);
            if (!pseudo)
                return std::nullopt;
            if (!computed_style_pseudo_ok(*pseudo, &name))
                return make_style_declaration(internals, nullptr, true);
        }
        js::Value const made = make_style_declaration(internals, static_cast<dom::Element*>(node), true);
        static_cast<StyleDeclarationObject*>(made.as_object())->pseudo = std::move(name);
        return made;
    });

    // The CSS namespace: supports() answers from the same <supports-condition>
    // evaluator @supports itself uses (css-conditional-3 §8) — not just
    // whether the text parses as some declaration, but whether the style
    // resolver actually knows the property and accepts the value.
    js::Object* css = interpreter.new_object();
    interpreter.global()->put(interpreter.key("CSS"), js::Value::object(css), js::builtin_attributes);
    define_operation(interpreter, *css, "supports", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const first = internals.to_utf8(js::argument(args, 0));
        if (!first)
            return std::nullopt;
        std::string condition_text = *first;
        if (args.size() > 1) {
            std::optional<std::string> const second = internals.to_utf8(args[1]);
            if (!second)
                return std::nullopt;
            // The two-argument form is the one-argument form given
            // "property: value" — itself supported only via §8's implicit
            // parentheses, since a bare declaration is not a
            // <supports-condition> on its own.
            condition_text = *first + ": " + *second;
        }
        return js::Value::boolean(css::supports_condition_text_matches(condition_text));
    });
    // CSS.registerProperty (css-properties-values-api-1 §4.1).
    define_operation(interpreter, *css, "registerProperty", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        js::Value const definition = js::argument(args, 0);
        if (!definition.is_object())
            return interp.throw_type_error("Failed to execute 'registerProperty' on 'CSS': parameter 1 is not of type 'PropertyDefinition'.");
        auto const member = [&](char const* name) -> std::optional<js::Value> { return interp.get(definition, name); };
        std::optional<js::Value> const name_value = member("name");
        if (!name_value)
            return std::nullopt;
        if (name_value->is_undefined())
            return interp.throw_type_error("Failed to execute 'registerProperty' on 'CSS': required member name is undefined.");
        std::optional<std::string> const name = internals.to_utf8(*name_value);
        if (!name)
            return std::nullopt;
        std::optional<js::Value> const inherits_value = member("inherits");
        if (!inherits_value)
            return std::nullopt;
        if (inherits_value->is_undefined())
            return interp.throw_type_error("Failed to execute 'registerProperty' on 'CSS': required member inherits is undefined.");
        bool const inherits = js::Interpreter::to_boolean(*inherits_value);
        std::optional<js::Value> const initial_value = member("initialValue");
        if (!initial_value)
            return std::nullopt;
        std::optional<std::string> initial;
        if (!initial_value->is_undefined()) {
            initial = internals.to_utf8(*initial_value);
            if (!initial)
                return std::nullopt;
        }
        std::optional<js::Value> const syntax_value = member("syntax");
        if (!syntax_value)
            return std::nullopt;
        std::string syntax_text = "*";
        if (!syntax_value->is_undefined()) {
            std::optional<std::string> text = internals.to_utf8(*syntax_value);
            if (!text)
                return std::nullopt;
            syntax_text = std::move(*text);
        }
        if (!name->starts_with("--") || name->size() < 3) {
            internals.throw_dom_exception("SyntaxError", "The name provided is not a custom property name.");
            return std::nullopt;
        }
        std::optional<css::PropertySyntax> syntax = css::parse_property_syntax(syntax_text);
        if (!syntax) {
            internals.throw_dom_exception("SyntaxError", "The syntax provided is not a valid custom property syntax.");
            return std::nullopt;
        }
        // The rule's own reading of its descriptors decides the rest.
        std::vector<css::Declaration> descriptors = css::parse_declaration_list(
            "syntax: \"" + std::string() + "\"; inherits: " + (inherits ? "true" : "false") + ";" + (initial ? " initial-value: " + *initial + ";" : std::string()));
        descriptors.erase(descriptors.begin());
        css::Declaration syntax_descriptor;
        syntax_descriptor.name = "syntax";
        css::ComponentValue quoted;
        css::Token token;
        token.type = css::Token::Type::String;
        token.value = syntax_text;
        quoted.value = std::move(token);
        syntax_descriptor.value = { quoted };
        descriptors.insert(descriptors.begin(), std::move(syntax_descriptor));
        bool const initial_given = initial && std::any_of(descriptors.begin(), descriptors.end(), [](css::Declaration const& d) { return d.name == "initial-value"; });
        if (initial && !initial_given && !syntax->universal) {
            internals.throw_dom_exception("SyntaxError", "The initial value provided does not parse for the given syntax.");
            return std::nullopt;
        }
        std::optional<css::Registration> made = css::property_rule_registration(*name, descriptors, css::plain_value_readers());
        if (!made) {
            internals.throw_dom_exception("SyntaxError",
                initial ? "The initial value provided does not parse, or is not computationally independent, for the given syntax."
                        : "An initial value is required for a syntax other than '*'.");
            return std::nullopt;
        }
        if (!css::register_property(*internals.document, std::move(*made))) {
            internals.throw_dom_exception("InvalidModificationError", "The name provided has already been registered.");
            return std::nullopt;
        }
        // Every style may read it now.
        internals.document->mark_style_everything();
        ++internals.mutations;
        return js::Value::undefined();
    });
    define_operation(interpreter, *css, "escape", 1, [](js::Interpreter& interp, js::Value const&, Args args) -> Native {
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        std::string out;
        for (std::size_t i = 0; i < text->size(); ++i) {
            char const c = (*text)[i];
            bool const digit = c >= '0' && c <= '9';
            bool const letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            if (c == '\0') {
                out += "\xEF\xBF\xBD";
            } else if (digit && (i == 0 || (i == 1 && (*text)[0] == '-'))) {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\%x ", static_cast<unsigned>(c));
                out += buffer;
            } else if (letter || digit || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80) {
                out += c;
            } else {
                out += '\\';
                out += c;
            }
        }
        return internals.string(out);
    });
    install_typed_om(in);
}

}

namespace sashfold::bindings {

std::string css_declarations_text(std::vector<css::Declaration> const& declarations)
{
    return block_text(declarations);
}

std::string css_values_text(std::vector<css::ComponentValue> const& values)
{
    std::string out;
    serialize_values(values, out);
    return out;
}

std::string computed_value_text(Realm::Internals& in, dom::Element& element, css::ComputedStyle const& style, std::string const& name)
{
    return computed_property(in, element, style, name, false);
}

void write_inline_declaration(Realm::Internals& in, dom::Element& element, std::string const& name, std::string const& value)
{
    std::vector<css::Declaration> declarations = declarations_of(element);
    std::string const before = serialize_declarations(declarations);
    // A write that changes nothing is not made: no attribute change, no
    // mutation record.
    if (edit_declaration(declarations, name, value, false) && serialize_declarations(declarations) != before)
        write_declarations(in, element, declarations);
}

}

namespace sashfold::bindings {

std::vector<std::pair<std::string, std::string>> Realm::computed_values(dom::Element const& element, css::ComputedStyle const& style)
{
    std::vector<std::pair<std::string, std::string>> values;
    auto& of = const_cast<dom::Element&>(element);
    for (std::string_view const name : computed_longhands) {
        if (std::string text = computed_value_text(*m_internals, of, style, std::string(name)); !text.empty())
            values.emplace_back(name, std::move(text));
    }
    std::sort(values.begin(), values.end());
    return values;
}

js::Value make_rule_style_declaration(Realm::Internals& in, std::shared_ptr<DeclarationStore> store, js::Object* owner_rule, bool position_try)
{
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(owner_rule));
    StyleDeclarationObject* style = in.interpreter.heap().allocate<StyleDeclarationObject>(
        in.prototype(position_try ? "CSSPositionTryDescriptors" : "CSSStyleDeclaration"), *in.realm_record, nullptr, false);
    style->store = std::move(store);
    style->owner_rule = owner_rule;
    style->position_try = position_try;
    return js::Value::object(style);
}

}
