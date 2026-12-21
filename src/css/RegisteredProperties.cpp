#include "css/RegisteredProperties.h"

#include "core/Ascii.h"
#include "css/ComputedStyle.h"
#include "css/Easing.h"
#include "dom/Dom.h"

#include <algorithm>
#include <cmath>

namespace sashfold::css {

namespace {

using Type = SyntaxComponent::Type;

std::string ascii_lower(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    return out;
}

constexpr std::pair<std::string_view, Type> type_names[] = {
    { "angle", Type::Angle }, { "color", Type::Color }, { "custom-ident", Type::CustomIdent }, { "image", Type::Image },
    { "integer", Type::Integer }, { "length", Type::Length }, { "length-percentage", Type::LengthPercentage },
    { "number", Type::Number }, { "percentage", Type::Percentage }, { "resolution", Type::Resolution }, { "string", Type::String },
    { "time", Type::Time }, { "url", Type::Url }, { "transform-function", Type::TransformFunction },
    { "transform-list", Type::TransformList },
};

bool css_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

bool wide_keyword(std::string_view word)
{
    for (std::string_view const wide : { "initial", "inherit", "unset", "revert", "revert-layer", "default" }) {
        if (ascii_ci_equals(word, wide))
            return true;
    }
    return false;
}

std::string number_text(double value) { return serialize_css_number(value); }

std::vector<ComponentValue> significant_of(std::vector<ComponentValue> const& values)
{
    std::vector<ComponentValue> out;
    for (ComponentValue const& value : values) {
        if (!value.is_token(Token::Type::Whitespace))
            out.push_back(value);
    }
    return out;
}

std::string color_text(Color const& color)
{
    if (color.a == 255)
        return "rgb(" + std::to_string(color.r) + ", " + std::to_string(color.g) + ", " + std::to_string(color.b) + ")";
    double const fraction = static_cast<double>(color.a) / 255;
    double alpha = std::round(fraction * 100) / 100;
    if (std::lround(alpha * 255) != color.a)
        alpha = std::round(fraction * 1000) / 1000;
    return "rgba(" + std::to_string(color.r) + ", " + std::to_string(color.g) + ", " + std::to_string(color.b) + ", " + number_text(alpha) + ")";
}

std::string length_text(LengthPercent const& length, float per)
{
    switch (length.kind) {
    case LengthPercent::Kind::Px: return number_text(static_cast<double>(length.value / per)) + "px";
    case LengthPercent::Kind::Percent: return number_text(static_cast<double>(length.value)) + "%";
    case LengthPercent::Kind::Calc: {
        double const px = static_cast<double>(length.value / per);
        return "calc(" + number_text(static_cast<double>(length.percent)) + "% " + (px < 0 ? "- " : "+ ") + number_text(std::fabs(px)) + "px)";
    }
    default: return {};
    }
}

std::string serialized(ComponentValue const& value);

std::string serialized(std::vector<ComponentValue> const& values)
{
    std::string out;
    for (ComponentValue const& value : values)
        out += serialized(value);
    return out;
}

std::string serialized(ComponentValue const& value)
{
    if (value.is_function())
        return value.function().name + "(" + serialized(value.function().values) + ")";
    if (value.is_block()) {
        Token::Type const open = value.block().open;
        char const* const ends = open == Token::Type::OpenSquare ? "[]" : open == Token::Type::OpenBrace ? "{}" : "()";
        return ends[0] + serialized(value.block().values) + ends[1];
    }
    Token const& token = value.token();
    switch (token.type) {
    case Token::Type::Ident: return token.value;
    case Token::Type::String: return "\"" + token.value + "\"";
    case Token::Type::Url: return "url(\"" + token.value + "\")";
    case Token::Type::Number: return number_text(token.numeric_value);
    case Token::Type::Percentage: return number_text(token.numeric_value) + "%";
    case Token::Type::Dimension: return number_text(token.numeric_value) + token.unit;
    case Token::Type::Hash: return "#" + token.value;
    case Token::Type::Whitespace: return " ";
    case Token::Type::Comma: return ",";
    case Token::Type::Delim: return std::string(1, static_cast<char>(token.delim));
    default: return {};
    }
}

// One value of one component, computed and written; nullopt for no match.
std::optional<std::string> compute_one(SyntaxComponent const& component, ComponentValue const& value, ValueReaders const& readers)
{
    float const per = readers.device_scale > 0 ? readers.device_scale : 1;
    bool const word = value.is_token(Token::Type::Ident);
    switch (component.type) {
    case Type::Ident:
        return word && value.token().value == component.ident ? std::optional(component.ident) : std::nullopt;
    case Type::CustomIdent:
        return word && !wide_keyword(value.token().value) ? std::optional(value.token().value) : std::nullopt;
    case Type::String:
        return value.is_token(Token::Type::String) ? std::optional(serialized(value)) : std::nullopt;
    case Type::Url:
        return value.is_token(Token::Type::Url) || (value.is_function() && ascii_ci_equals(value.function().name, "url"))
            ? std::optional(serialized(value))
            : std::nullopt;
    case Type::Image: {
        if (value.is_token(Token::Type::Url))
            return serialized(value);
        if (!value.is_function())
            return std::nullopt;
        std::string const name = ascii_lower(value.function().name);
        return name == "url" || name.ends_with("gradient") || name == "image-set" || name == "cross-fade" ? std::optional(serialized(value))
                                                                                                         : std::nullopt;
    }
    case Type::TransformFunction: {
        static constexpr std::string_view functions[] = { "matrix", "matrix3d", "translate", "translate3d", "translatex", "translatey",
            "translatez", "scale", "scale3d", "scalex", "scaley", "scalez", "rotate", "rotate3d", "rotatex", "rotatey", "rotatez", "skew",
            "skewx", "skewy", "perspective" };
        if (!value.is_function())
            return std::nullopt;
        std::string const name = ascii_lower(value.function().name);
        return std::find(std::begin(functions), std::end(functions), name) != std::end(functions) ? std::optional(serialized(value))
                                                                                                    : std::nullopt;
    }
    case Type::TransformList: return std::nullopt; // read whole, below
    case Type::Color: {
        if (word && ascii_ci_equals(value.token().value, "currentcolor"))
            return "currentcolor";
        std::optional<Color> const color = readers.color ? readers.color(value) : std::nullopt;
        return color ? std::optional(color_text(*color)) : std::nullopt;
    }
    case Type::Length: {
        std::optional<LengthPercent> const length = readers.length ? readers.length(value, false) : std::nullopt;
        return length && length->kind == LengthPercent::Kind::Px ? std::optional(length_text(*length, per)) : std::nullopt;
    }
    case Type::LengthPercentage: {
        std::optional<LengthPercent> const length = readers.length ? readers.length(value, true) : std::nullopt;
        if (!length)
            return std::nullopt;
        std::string text = length_text(*length, per);
        // A percentage that came to nothing is still one: calc(0% + 10px)
        // keeps what it is a percentage of (css-values-4 §10.10).
        auto const holds_percent = [](auto const& self, ComponentValue const& part) -> bool {
            if (part.is_token(Token::Type::Percentage))
                return true;
            if (part.is_function())
                return std::any_of(part.function().values.begin(), part.function().values.end(), [&](ComponentValue const& inner) { return self(self, inner); });
            return false;
        };
        if (length->kind == LengthPercent::Kind::Px && holds_percent(holds_percent, value))
            text = "calc(0% + " + text + ")";
        return text.empty() ? std::nullopt : std::optional(std::move(text));
    }
    case Type::Percentage: {
        if (value.is_token(Token::Type::Percentage))
            return number_text(value.token().numeric_value) + "%";
        std::optional<double> const percent = readers.percentage ? readers.percentage(value) : std::nullopt;
        return percent ? std::optional(number_text(*percent) + "%") : std::nullopt;
    }
    case Type::Number:
    case Type::Integer: {
        std::optional<double> number;
        if (value.is_token(Token::Type::Number)) {
            if (component.type == Type::Integer && value.token().numeric_type != Token::NumericType::Integer)
                return std::nullopt;
            number = value.token().numeric_value;
        } else if (value.is_function() && readers.number) {
            number = readers.number(value);
            if (number && component.type == Type::Integer)
                number = std::floor(*number + 0.5);
        }
        return number ? std::optional(number_text(*number)) : std::nullopt;
    }
    case Type::Angle: {
        std::optional<double> const degrees = readers.angle ? readers.angle(value) : std::nullopt;
        return degrees && !value.is_token(Token::Type::Number) ? std::optional(number_text(*degrees) + "deg") : std::nullopt;
    }
    case Type::Time: {
        std::optional<double> const ms = readers.time ? readers.time(value) : std::nullopt;
        return ms ? std::optional(number_text(*ms / 1000) + "s") : std::nullopt;
    }
    case Type::Resolution: {
        if (!value.is_token(Token::Type::Dimension))
            return std::nullopt;
        std::string const unit = ascii_lower(value.token().unit);
        double const n = value.token().numeric_value;
        double const dppx = unit == "dppx" || unit == "x" ? n : unit == "dpi" ? n / 96 : unit == "dpcm" ? n * 2.54 / 96 : -1;
        return unit == "dppx" || unit == "x" || unit == "dpi" || unit == "dpcm" ? std::optional(number_text(dppx) + "dppx") : std::nullopt;
    }
    }
    return std::nullopt;
}

// A list's items: by the whitespace between them, or by commas.
std::optional<std::vector<std::vector<ComponentValue>>> items_of(std::vector<ComponentValue> const& value, char multiplier)
{
    std::vector<std::vector<ComponentValue>> items(1);
    for (ComponentValue const& part : value) {
        bool const split = multiplier == '#' ? part.is_token(Token::Type::Comma) : part.is_token(Token::Type::Whitespace);
        if (split) {
            if (!items.back().empty() || multiplier == '#')
                items.emplace_back();
            continue;
        }
        if (part.is_token(Token::Type::Whitespace))
            continue;
        items.back().push_back(part);
    }
    if (multiplier != '#' && items.back().empty())
        items.pop_back();
    for (std::vector<ComponentValue> const& item : items) {
        if (item.size() != 1)
            return std::nullopt;
    }
    if (items.empty())
        return std::nullopt;
    return items;
}

// A computed value's numbers and what each is: what two values of one
// syntax are mixed by. Nullopt for one that does not mix.
struct Mixable {
    enum class Kind : std::uint8_t { Number, Unit, Color, Calc };
    Kind kind = Kind::Number;
    double a = 0, b = 0, c = 0, d = 0; // number / px+percent / rgba
    std::string unit;
};

std::optional<Mixable> mixable(ComponentValue const& value, Type type)
{
    Mixable out;
    if (value.is_token(Token::Type::Number) && (type == Type::Number || type == Type::Integer)) {
        out.a = value.token().numeric_value;
        return out;
    }
    if (value.is_token(Token::Type::Dimension) || value.is_token(Token::Type::Percentage)) {
        out.kind = Mixable::Kind::Unit;
        bool const percent = value.is_token(Token::Type::Percentage);
        out.unit = percent ? "%" : ascii_lower(value.token().unit);
        if (type == Type::LengthPercentage) {
            out.kind = Mixable::Kind::Calc;
            (percent ? out.b : out.a) = value.token().numeric_value;
            return out;
        }
        out.a = value.token().numeric_value;
        return out;
    }
    if (value.is_function()) {
        std::string const name = ascii_lower(value.function().name);
        std::vector<ComponentValue> const args = significant_of(value.function().values);
        if (type == Type::Color && (name == "rgb" || name == "rgba")) {
            std::vector<double> numbers;
            for (ComponentValue const& arg : args) {
                if (arg.is_token(Token::Type::Number))
                    numbers.push_back(arg.token().numeric_value);
            }
            if (numbers.size() < 3)
                return std::nullopt;
            out.kind = Mixable::Kind::Color;
            double const alpha = numbers.size() > 3 ? numbers[3] : 1;
            // Premultiplied.
            out.a = numbers[0] * alpha;
            out.b = numbers[1] * alpha;
            out.c = numbers[2] * alpha;
            out.d = alpha;
            return out;
        }
        if (type == Type::LengthPercentage && name == "calc") {
            // calc(P% + Lpx) or calc(P% - Lpx), as computed values are written.
            out.kind = Mixable::Kind::Calc;
            double sign = 1;
            for (ComponentValue const& arg : args) {
                if (arg.is_token(Token::Type::Percentage))
                    out.b = arg.token().numeric_value;
                else if (arg.is_token(Token::Type::Delim) && arg.token().delim == '-')
                    sign = -1;
                else if (arg.is_token(Token::Type::Dimension))
                    out.a = sign * arg.token().numeric_value;
            }
            return out;
        }
    }
    return std::nullopt;
}

std::string mixed_text(Mixable const& a, Mixable const& b, double p, Type type)
{
    auto const mix = [p](double x, double y) { return x + (y - x) * p; };
    switch (a.kind) {
    case Mixable::Kind::Number: {
        double value = mix(a.a, b.a);
        if (type == Type::Integer)
            value = std::floor(value + 0.5);
        return number_text(value);
    }
    case Mixable::Kind::Unit: return number_text(mix(a.a, b.a)) + a.unit;
    case Mixable::Kind::Calc: {
        double const px = mix(a.a, b.a);
        double const percent = mix(a.b, b.b);
        if (percent == 0 && a.unit != "%" && b.unit != "%")
            return number_text(px) + "px";
        if (px == 0 && a.unit == "%" && b.unit == "%")
            return number_text(percent) + "%";
        return "calc(" + number_text(percent) + "% " + (px < 0 ? "- " : "+ ") + number_text(std::fabs(px)) + "px)";
    }
    case Mixable::Kind::Color: {
        double const alpha = std::clamp(mix(a.d, b.d), 0.0, 1.0);
        Color color = Color::rgba(0, 0, 0, 0);
        if (alpha > 0) {
            auto const channel = [&](double x, double y) {
                return static_cast<std::uint8_t>(std::clamp(std::lround(mix(x, y) / alpha), 0L, 255L));
            };
            color = Color::rgba(channel(a.a, b.a), channel(a.b, b.b), channel(a.c, b.c), static_cast<std::uint8_t>(std::lround(alpha * 255)));
        }
        return color_text(color);
    }
    }
    return {};
}

}

std::optional<PropertySyntax> parse_property_syntax(std::string_view text)
{
    PropertySyntax syntax;
    syntax.text = std::string(text);
    std::size_t at = 0;
    auto const space = [&] {
        while (at < text.size() && css_space(text[at]))
            ++at;
    };
    space();
    if (at < text.size() && text[at] == '*') {
        ++at;
        space();
        return at == text.size() ? std::optional(syntax) : std::nullopt;
    }
    syntax.universal = false;
    while (true) {
        space();
        if (at >= text.size())
            return std::nullopt;
        SyntaxComponent component;
        if (text[at] == '<') {
            std::size_t const end = text.find('>', at);
            if (end == std::string_view::npos)
                return std::nullopt;
            std::string_view const name = text.substr(at + 1, end - at - 1);
            auto const found = std::find_if(std::begin(type_names), std::end(type_names), [&](auto const& entry) { return entry.first == name; });
            if (found == std::end(type_names))
                return std::nullopt;
            component.type = found->second;
            at = end + 1;
        } else {
            // An identifier as CSS reads one, its escapes included
            // (css-syntax-3 §4.3.7): `banan\61` is banana.
            std::string ident;
            bool starts_escaped = false;
            while (at < text.size() && !css_space(text[at]) && text[at] != '|' && text[at] != '+' && text[at] != '#') {
                unsigned char const c = static_cast<unsigned char>(text[at]);
                if (c == '\\') {
                    ++at;
                    if (at >= text.size() || text[at] == '\n')
                        return std::nullopt;
                    if (ident.empty())
                        starts_escaped = true;
                    std::uint32_t code = 0;
                    std::size_t digits = 0;
                    while (at < text.size() && digits < 6 && std::isxdigit(static_cast<unsigned char>(text[at]))) {
                        char const h = text[at++];
                        code = code * 16 + static_cast<std::uint32_t>(h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10);
                        ++digits;
                    }
                    if (digits == 0) {
                        ident += text[at++];
                        continue;
                    }
                    if (at < text.size() && css_space(text[at]))
                        ++at;
                    if (code == 0 || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
                        code = 0xFFFD;
                    if (code < 0x80) {
                        ident += static_cast<char>(code);
                    } else if (code < 0x800) {
                        ident += static_cast<char>(0xC0 | (code >> 6));
                        ident += static_cast<char>(0x80 | (code & 0x3F));
                    } else if (code < 0x10000) {
                        ident += static_cast<char>(0xE0 | (code >> 12));
                        ident += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                        ident += static_cast<char>(0x80 | (code & 0x3F));
                    } else {
                        ident += static_cast<char>(0xF0 | (code >> 18));
                        ident += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                        ident += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                        ident += static_cast<char>(0x80 | (code & 0x3F));
                    }
                    continue;
                }
                if (!(std::isalnum(c) || c == '-' || c == '_' || c >= 0x80))
                    return std::nullopt;
                ident += text[at++];
            }
            if (ident.empty() || wide_keyword(ident)
                || (!starts_escaped && (std::isdigit(static_cast<unsigned char>(ident[0]))
                        || (ident.size() > 1 && ident[0] == '-' && std::isdigit(static_cast<unsigned char>(ident[1]))))))
                return std::nullopt;
            component.type = Type::Ident;
            component.ident = std::move(ident);
        }
        if (at < text.size() && (text[at] == '+' || text[at] == '#')) {
            if (component.type == Type::TransformList)
                return std::nullopt; // already a list
            component.multiplier = text[at++];
        }
        syntax.components.push_back(std::move(component));
        space();
        if (at == text.size())
            return syntax;
        if (text[at] != '|')
            return std::nullopt;
        ++at;
    }
}

std::optional<std::vector<ComponentValue>> compute_registered(
    PropertySyntax const& syntax, std::vector<ComponentValue> const& value, ValueReaders const& readers)
{
    if (syntax.universal)
        return value;
    std::vector<ComponentValue> const parts = significant_of(value);
    if (parts.empty())
        return std::nullopt;
    for (SyntaxComponent const& component : syntax.components) {
        std::string text;
        if (component.type == Type::TransformList) {
            bool all = true;
            for (ComponentValue const& part : parts) {
                SyntaxComponent one;
                one.type = Type::TransformFunction;
                std::optional<std::string> const made = compute_one(one, part, readers);
                if (!made) {
                    all = false;
                    break;
                }
                text += (text.empty() ? "" : " ") + *made;
            }
            if (!all)
                continue;
        } else if (component.multiplier) {
            std::optional<std::vector<std::vector<ComponentValue>>> const items = items_of(value, component.multiplier);
            if (!items)
                continue;
            bool all = true;
            for (std::vector<ComponentValue> const& item : *items) {
                std::optional<std::string> const made = compute_one(component, item[0], readers);
                if (!made) {
                    all = false;
                    break;
                }
                text += (text.empty() ? "" : component.multiplier == '#' ? ", " : " ") + *made;
            }
            if (!all)
                continue;
        } else {
            if (parts.size() != 1)
                continue;
            std::optional<std::string> const made = compute_one(component, parts[0], readers);
            if (!made)
                continue;
            text = *made;
        }
        return parse_component_value_list(text);
    }
    return std::nullopt;
}

bool computationally_independent(std::vector<ComponentValue> const& value)
{
    for (ComponentValue const& part : value) {
        if (part.is_function()) {
            std::string const name = ascii_lower(part.function().name);
            if (name == "var" || name == "env" || name == "attr" || !computationally_independent(part.function().values))
                return false;
            continue;
        }
        if (part.is_block()) {
            if (!computationally_independent(part.block().values))
                return false;
            continue;
        }
        if (part.is_token(Token::Type::Dimension)) {
            // What reads the element is out: font sizes, line heights,
            // containers. The viewport is the page's, the same for all.
            static constexpr std::string_view absolute[] = { "px", "cm", "mm", "q", "in", "pt", "pc", "deg", "rad", "grad", "turn", "s", "ms",
                "dpi", "dpcm", "dppx", "x", "hz", "khz", "vw", "vh", "vi", "vb", "vmin", "vmax", "svw", "svh", "svi", "svb", "svmin",
                "svmax", "lvw", "lvh", "lvi", "lvb", "lvmin", "lvmax", "dvw", "dvh", "dvi", "dvb", "dvmin", "dvmax" };
            std::string const unit = ascii_lower(part.token().unit);
            if (std::find(std::begin(absolute), std::end(absolute), unit) == std::end(absolute))
                return false;
        }
    }
    return true;
}

std::optional<Registration> property_rule_registration(std::string const& name, std::vector<Declaration> const& descriptors,
    ValueReaders const& readers)
{
    Registration made;
    made.name = name;
    std::optional<std::string> syntax_text;
    std::optional<bool> inherits;
    std::optional<std::vector<ComponentValue>> initial;
    for (Declaration const& descriptor : descriptors) {
        std::vector<ComponentValue> const parts = significant_of(descriptor.value);
        std::string const key = ascii_lower(descriptor.name);
        if (key == "syntax" && parts.size() == 1 && parts[0].is_token(Token::Type::String))
            syntax_text = parts[0].token().value;
        else if (key == "inherits" && parts.size() == 1 && parts[0].is_token(Token::Type::Ident)
            && (ascii_ci_equals(parts[0].token().value, "true") || ascii_ci_equals(parts[0].token().value, "false")))
            inherits = ascii_ci_equals(parts[0].token().value, "true");
        else if (key == "initial-value")
            initial = descriptor.value;
    }
    if (!syntax_text || !inherits)
        return std::nullopt;
    std::optional<PropertySyntax> syntax = parse_property_syntax(*syntax_text);
    if (!syntax)
        return std::nullopt;
    made.syntax = std::move(*syntax);
    made.inherits = *inherits;
    if (initial) {
        std::vector<ComponentValue> trimmed = *initial;
        while (!trimmed.empty() && trimmed.front().is_token(Token::Type::Whitespace))
            trimmed.erase(trimmed.begin());
        while (!trimmed.empty() && trimmed.back().is_token(Token::Type::Whitespace))
            trimmed.pop_back();
        made.initial_text = serialized(trimmed);
        if (!made.syntax.universal) {
            if (!computationally_independent(trimmed))
                return std::nullopt;
            std::optional<std::vector<ComponentValue>> computed = compute_registered(made.syntax, trimmed, readers);
            if (!computed)
                return std::nullopt;
            made.initial = std::move(*computed);
        } else {
            made.initial = std::move(trimmed);
        }
    } else if (!made.syntax.universal) {
        return std::nullopt;
    }
    return made;
}

std::optional<std::vector<ComponentValue>> add_registered(
    PropertySyntax const& syntax, std::vector<ComponentValue> const& a, std::vector<ComponentValue> const& b)
{
    // a + b is where a line from a through b's distance from nothing goes.
    if (syntax.universal || syntax.components.empty())
        return std::nullopt;
    std::vector<ComponentValue> const left = significant_of(a);
    std::vector<ComponentValue> const right = significant_of(b);
    for (SyntaxComponent const& component : syntax.components) {
        Type const type = component.type;
        std::vector<ComponentValue> items_a;
        std::vector<ComponentValue> items_b;
        for (auto const& [from, into] : { std::pair { &left, &items_a }, std::pair { &right, &items_b } }) {
            for (ComponentValue const& part : *from) {
                if (!part.is_token(Token::Type::Comma))
                    into->push_back(part);
            }
        }
        if (items_a.empty() || items_a.size() != items_b.size() || (!component.multiplier && items_a.size() != 1))
            continue;
        std::string text;
        bool all = true;
        for (std::size_t i = 0; i < items_a.size(); ++i) {
            std::optional<Mixable> x = mixable(items_a[i], type);
            std::optional<Mixable> const y = mixable(items_b[i], type);
            if (!x || !y || x->kind != y->kind || (x->kind == Mixable::Kind::Unit && x->unit != y->unit)) {
                all = false;
                break;
            }
            Mixable sum = *x;
            sum.a += y->a;
            sum.b += y->b;
            sum.c += y->c;
            sum.d = x->kind == Mixable::Kind::Color ? std::min(1.0, x->d + y->d) : sum.d + y->d;
            if (x->kind == Mixable::Kind::Calc && (x->unit == "%" || y->unit == "%") && (sum.a != 0 || x->unit != y->unit))
                sum.unit.clear();
            text += (i == 0 ? "" : component.multiplier == '#' ? ", " : " ") + mixed_text(sum, sum, 0, type);
        }
        if (all)
            return parse_component_value_list(text);
    }
    return std::nullopt;
}

std::optional<std::vector<ComponentValue>> interpolate_registered(
    PropertySyntax const& syntax, std::vector<ComponentValue> const& a, std::vector<ComponentValue> const& b, double p)
{
    if (syntax.universal || syntax.components.empty())
        return std::nullopt;
    std::vector<ComponentValue> const left = significant_of(a);
    std::vector<ComponentValue> const right = significant_of(b);
    for (SyntaxComponent const& component : syntax.components) {
        Type const type = component.type;
        if (type == Type::TransformFunction || type == Type::TransformList) {
            // Function by function, the same functions with the same
            // arguments in kind: each number mixed in its own unit.
            if (left.size() != right.size() || left.empty())
                continue;
            std::string text;
            bool all = true;
            for (std::size_t i = 0; i < left.size() && all; ++i) {
                if (!left[i].is_function() || !right[i].is_function()
                    || !ascii_ci_equals(left[i].function().name, right[i].function().name)) {
                    all = false;
                    break;
                }
                std::vector<ComponentValue> const x = significant_of(left[i].function().values);
                std::vector<ComponentValue> const y = significant_of(right[i].function().values);
                if (x.size() != y.size()) {
                    all = false;
                    break;
                }
                text += (i == 0 ? "" : " ") + ascii_lower(left[i].function().name) + "(";
                for (std::size_t j = 0; j < x.size(); ++j) {
                    if (x[j].is_token(Token::Type::Comma) && y[j].is_token(Token::Type::Comma)) {
                        text += ", ";
                        continue;
                    }
                    bool const numbers = x[j].is_token() && y[j].is_token() && x[j].token().type == y[j].token().type
                        && (x[j].token().type == Token::Type::Number || x[j].token().type == Token::Type::Percentage
                            || (x[j].token().type == Token::Type::Dimension && ascii_ci_equals(x[j].token().unit, y[j].token().unit)));
                    if (!numbers) {
                        all = false;
                        break;
                    }
                    double const value = x[j].token().numeric_value + (y[j].token().numeric_value - x[j].token().numeric_value) * p;
                    text += (j == 0 || text.back() == ' ' ? "" : " ") + number_text(value)
                        + (x[j].token().type == Token::Type::Percentage ? "%" : x[j].token().type == Token::Type::Dimension ? ascii_lower(x[j].token().unit) : "");
                }
                text += ")";
            }
            if (all)
                return parse_component_value_list(text);
            continue;
        }
        if (type != Type::Number && type != Type::Integer && type != Type::Length && type != Type::LengthPercentage && type != Type::Percentage
            && type != Type::Color && type != Type::Angle && type != Type::Time && type != Type::Resolution)
            continue;
        // Lists mix item by item, when they are as long as each other.
        std::vector<ComponentValue> items_a;
        std::vector<ComponentValue> items_b;
        for (auto const& [from, into] : { std::pair { &left, &items_a }, std::pair { &right, &items_b } }) {
            for (ComponentValue const& part : *from) {
                if (!part.is_token(Token::Type::Comma))
                    into->push_back(part);
            }
        }
        if (items_a.empty() || items_a.size() != items_b.size() || (!component.multiplier && items_a.size() != 1))
            continue;
        std::string text;
        bool all = true;
        for (std::size_t i = 0; i < items_a.size(); ++i) {
            std::optional<Mixable> const x = mixable(items_a[i], type);
            std::optional<Mixable> const y = mixable(items_b[i], type);
            if (!x || !y || x->kind != y->kind || (x->kind == Mixable::Kind::Unit && x->unit != y->unit)) {
                all = false;
                break;
            }
            text += (i == 0 ? "" : component.multiplier == '#' ? ", " : " ") + mixed_text(*x, *y, p, type);
        }
        if (all)
            return parse_component_value_list(text);
    }
    return std::nullopt;
}

namespace {

struct ScriptRegistrations final : dom::DocumentRegistrationsBase {
    Registrations registrations;
    std::uint64_t version = 0;
};

thread_local std::shared_ptr<Registrations const> t_in_force;

}

Registrations const* script_registrations(dom::Document const& document)
{
    auto const* const held = static_cast<ScriptRegistrations const*>(document.registered_properties.get());
    return held && !held->registrations.empty() ? &held->registrations : nullptr;
}

std::uint64_t script_registrations_version(dom::Document const& document)
{
    auto const* const held = static_cast<ScriptRegistrations const*>(document.registered_properties.get());
    return held ? held->version : 0;
}

bool register_property(dom::Document& document, Registration registration)
{
    if (!document.registered_properties)
        document.registered_properties = std::make_unique<ScriptRegistrations>();
    auto& held = static_cast<ScriptRegistrations&>(*document.registered_properties);
    std::string const name = registration.name;
    if (held.registrations.contains(name))
        return false;
    held.registrations.emplace(name, std::move(registration));
    ++held.version;
    return true;
}

void set_registrations_in_force(std::shared_ptr<Registrations const> registrations) { t_in_force = std::move(registrations); }

std::shared_ptr<Registrations const> const& registrations_in_force() { return t_in_force; }

}
