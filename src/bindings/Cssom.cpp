// The CSS Object Model's sheets and rules (CSSOM §6): document.styleSheets,
// a <style> or <link> element's sheet, CSSStyleSheet with its rules and
// insertRule/deleteRule, sheets a script constructs and adopts, and the
// CSSRule family over each kind of rule the engine reads. A sheet the
// object model has touched is written back as text for the cascade
// (dom::ScriptedSheet), which is what the style-in-script libraries rely
// on: they build a page's whole style through insertRule.

#include "bindings/Internal.h"

#include "core/Ascii.h"
#include "css/RegisteredProperties.h"
#include "css/ContainerQueries.h"
#include "css/Parser.h"
#include "css/AnchorStyle.h"
#include "css/Selector.h"
#include "css/StyleResolver.h"
#include "css/Stylesheets.h"
#include "dom/Dom.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace sashfold::bindings {

namespace {

std::string lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// --- The rules, as the object model holds them ---------------------------------------

enum class RuleKind : std::uint8_t {
    Style,
    Import,
    Media,
    FontFace,
    Page,
    Keyframes,
    Keyframe,
    Namespace,
    CounterStyle,
    Supports,
    FontFeatureValues,
    Container,
    LayerBlock,
    LayerStatement,
    Scope,
    StartingStyle,
    Property,
    NestedDeclarations,
    FontPaletteValues,
    PositionTry,
};

// CSSRule.type (CSSOM §6.4.1): the legacy numbers, 0 for the kinds made
// after them.
int legacy_type(RuleKind kind)
{
    switch (kind) {
    case RuleKind::Style: return 1;
    case RuleKind::Import: return 3;
    case RuleKind::Media: return 4;
    case RuleKind::FontFace: return 5;
    case RuleKind::Page: return 6;
    case RuleKind::Keyframes: return 7;
    case RuleKind::Keyframe: return 8;
    case RuleKind::Namespace: return 10;
    case RuleKind::CounterStyle: return 11;
    case RuleKind::Supports: return 12;
    case RuleKind::FontFeatureValues: return 14;
    default: return 0;
    }
}

std::string_view interface_of(RuleKind kind)
{
    switch (kind) {
    case RuleKind::Style: return "CSSStyleRule";
    case RuleKind::Import: return "CSSImportRule";
    case RuleKind::Media: return "CSSMediaRule";
    case RuleKind::FontFace: return "CSSFontFaceRule";
    case RuleKind::Page: return "CSSPageRule";
    case RuleKind::Keyframes: return "CSSKeyframesRule";
    case RuleKind::Keyframe: return "CSSKeyframeRule";
    case RuleKind::Namespace: return "CSSNamespaceRule";
    case RuleKind::CounterStyle: return "CSSCounterStyleRule";
    case RuleKind::Supports: return "CSSSupportsRule";
    case RuleKind::FontFeatureValues: return "CSSFontFeatureValuesRule";
    case RuleKind::Container: return "CSSContainerRule";
    case RuleKind::LayerBlock: return "CSSLayerBlockRule";
    case RuleKind::LayerStatement: return "CSSLayerStatementRule";
    case RuleKind::Scope: return "CSSScopeRule";
    case RuleKind::StartingStyle: return "CSSStartingStyleRule";
    case RuleKind::Property: return "CSSPropertyRule";
    case RuleKind::NestedDeclarations: return "CSSNestedDeclarations";
    case RuleKind::FontPaletteValues: return "CSSFontPaletteValuesRule";
    case RuleKind::PositionTry: return "CSSPositionTryRule";
    }
    return "CSSRule";
}

// Component values without the whitespace between them.
std::vector<css::ComponentValue> significant_values(std::vector<css::ComponentValue> const& values)
{
    std::vector<css::ComponentValue> out;
    for (css::ComponentValue const& value : values) {
        if (!value.is_token(css::Token::Type::Whitespace))
            out.push_back(value);
    }
    return out;
}

// The kinds that hold declarations.
bool holds_declarations(RuleKind kind)
{
    switch (kind) {
    case RuleKind::Style:
    case RuleKind::FontFace:
    case RuleKind::Page:
    case RuleKind::Keyframe:
    case RuleKind::CounterStyle:
    case RuleKind::Property:
    case RuleKind::NestedDeclarations:
    case RuleKind::FontPaletteValues:
    case RuleKind::PositionTry:
        return true;
    default:
        return false;
    }
}

// An @counter-style rule's descriptors, in the order they are written out.
constexpr std::string_view counter_style_descriptor_names[] = {
    "system", "symbols", "additive-symbols", "negative", "prefix", "suffix", "range", "pad", "speak-as", "fallback",
};

// One descriptor's value in canonical text, or nothing for a value the
// descriptor does not take.
std::optional<std::string> counter_style_descriptor(std::string_view name, std::vector<css::ComponentValue> const& value)
{
    return css::counter_style_descriptor_text(
        name, value, [](css::ComponentValue const& number) { return css::parse_number_value(number); },
        [](css::ComponentValue const& written) { return css_values_text({ written }); });
}

// The declarations of an @counter-style block as the rule keeps them: the
// last valid one of each descriptor, canonical.
std::vector<css::Declaration> counter_style_descriptors(std::vector<css::Declaration> const& written)
{
    std::vector<css::Declaration> kept;
    for (std::string_view const name : counter_style_descriptor_names) {
        for (auto it = written.rbegin(); it != written.rend(); ++it) {
            if (it->important || !ascii_ci_equals(it->name, name))
                continue;
            if (std::optional<std::string> const text = counter_style_descriptor(name, it->value)) {
                css::Declaration declaration;
                declaration.name = std::string(name);
                declaration.value = css::parse_component_value_list(*text);
                kept.push_back(std::move(declaration));
                break;
            }
        }
    }
    return kept;
}

struct CssomRule;
using RulePtr = std::shared_ptr<CssomRule>;

struct CssomRule {
    RuleKind kind = RuleKind::Style;
    std::string name; // the at-rule's name, lower case
    std::string prelude; // selectorText, the condition, the layer's name, the key...
    std::vector<css::Declaration> declarations;
    // What the declarations were last read under (DeclarationStore::stamp);
    // 0 once they have changed, until they are read again.
    mutable std::uint64_t declarations_stamp = 0;
    std::vector<RulePtr> rules;
    CssomRule* parent = nullptr;
    // The rule written as text, kept until it or something in it changes:
    // a sheet of thousands of rules is written by joining these.
    mutable std::string text;
    mutable bool written = false;
    js::HeldOutside held; // one a script put in, against the script's heap
};

struct CssomSheet {
    std::vector<RulePtr> rules;
};

// Every rule above `rule` is written again too: their text holds its.
void unwritten(CssomRule* rule)
{
    for (; rule; rule = rule->parent)
        rule->written = false;
}

// A run of component values as text, its whitespace runs one space each,
// none at either end.
std::string tidy(std::vector<css::ComponentValue> const& values)
{
    std::string const raw = css_values_text(values);
    std::string out;
    out.reserve(raw.size());
    bool space = false;
    for (char const c : raw) {
        if (c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f') {
            space = !out.empty();
            continue;
        }
        if (space)
            out += ' ';
        space = false;
        out += c;
    }
    return out;
}

// An @container prelude as text: each anchored() query in it that reads as
// one is written in its canonical form (css-anchor-position-2 §3.1); one that
// does not is a <general-enclosed>, as it was written, and so is the rest.
std::string container_prelude_text(std::vector<css::ComponentValue> const& prelude)
{
    std::function<std::optional<std::string>(std::vector<css::ComponentValue> const&)> const condition
        = [&](std::vector<css::ComponentValue> const& values) -> std::optional<std::string> {
        std::vector<css::ComponentValue> const items = significant_values(values);
        if (items.empty())
            return std::nullopt;
        // fallback, fallback: <value>
        if (items[0].is_token(css::Token::Type::Ident) && ascii_lower(items[0].token().value) == "fallback") {
            if (items.size() == 1)
                return "fallback";
            if (items.size() < 3 || !items[1].is_token(css::Token::Type::Colon))
                return std::nullopt;
            std::vector<css::ComponentValue const*> value;
            for (std::size_t i = 2; i < items.size(); ++i)
                value.push_back(&items[i]);
            std::optional<css::FallbackQuery> const query = css::parse_fallback_query(value);
            return query ? std::optional("fallback: " + css::fallback_query_text(*query)) : std::nullopt;
        }
        std::string out;
        for (css::ComponentValue const& item : items) {
            std::string text;
            if (item.is_block()) {
                std::optional<std::string> const inner = condition(item.block().values);
                if (!inner)
                    return std::nullopt;
                text = "(" + *inner + ")";
            } else if (item.is_token(css::Token::Type::Ident)) {
                text = ascii_lower(item.token().value);
                if (text != "and" && text != "or" && text != "not")
                    return std::nullopt;
            } else {
                return std::nullopt;
            }
            out += (out.empty() ? "" : " ") + text;
        }
        return out;
    };
    std::string out;
    std::vector<css::ComponentValue> run;
    auto const flush = [&](bool more) {
        std::string const text = tidy(run);
        out += text;
        if (more && !text.empty() && !run.empty() && run.back().is_token(css::Token::Type::Whitespace))
            out += ' ';
        run.clear();
    };
    for (css::ComponentValue const& value : prelude) {
        if (value.is_function() && ascii_lower(value.function().name) == "anchored") {
            if (!out.empty() && !run.empty() && run.front().is_token(css::Token::Type::Whitespace))
                out += ' ';
            flush(true);
            std::optional<std::string> const inner = condition(value.function().values);
            out += inner ? "anchored(" + *inner + ")" : css_values_text({ value });
            continue;
        }
        run.push_back(value);
    }
    if (!out.empty() && !run.empty() && run.front().is_token(css::Token::Type::Whitespace) && !tidy(run).empty())
        out += ' ';
    flush(false);
    return out;
}

void write_rule(CssomRule const& rule, std::string& out, int depth);

void indent(std::string& out, int depth)
{
    out.append(static_cast<std::size_t>(depth) * 2, ' ');
}

// A block of rules, one to a line under the head, as Blink and Gecko
// write them: "@media x {\n  a { }\n}".
void write_block(CssomRule const& rule, std::string const& head, std::string& out, int depth)
{
    out += head + " {\n";
    if (holds_declarations(rule.kind) && !rule.declarations.empty()) {
        indent(out, depth + 1);
        out += css_declarations_text(rule.declarations);
        out += '\n';
    }
    for (RulePtr const& child : rule.rules) {
        indent(out, depth + 1);
        write_rule(*child, out, depth + 1);
        out += '\n';
    }
    indent(out, depth);
    out += '}';
}

void write_rule(CssomRule const& rule, std::string& out, int depth)
{
    if (rule.written && depth == 0) {
        out += rule.text;
        return;
    }
    std::string text;
    auto const declarations_block = [&](std::string const& head) {
        text = head + " {";
        std::string const declarations = css_declarations_text(rule.declarations);
        text += declarations.empty() ? " }" : " " + declarations + " }";
    };
    switch (rule.kind) {
    case RuleKind::Style:
        if (rule.rules.empty())
            declarations_block(rule.prelude);
        else
            write_block(rule, rule.prelude, text, depth);
        break;
    case RuleKind::NestedDeclarations:
        text = css_declarations_text(rule.declarations);
        break;
    case RuleKind::Keyframe:
        declarations_block(rule.prelude);
        break;
    case RuleKind::FontFace:
    case RuleKind::Page:
    case RuleKind::CounterStyle:
    case RuleKind::Property:
    case RuleKind::FontPaletteValues:
    case RuleKind::PositionTry:
        declarations_block("@" + rule.name + (rule.prelude.empty() ? "" : " " + rule.prelude));
        break;
    case RuleKind::Import:
    case RuleKind::Namespace:
    case RuleKind::LayerStatement:
        text = "@" + rule.name + " " + rule.prelude + ";";
        break;
    default:
        write_block(rule, "@" + rule.name + (rule.prelude.empty() ? "" : " " + rule.prelude), text, depth);
        break;
    }
    if (depth == 0) {
        rule.text = text;
        rule.written = true;
    }
    out += text;
}

std::string rule_text(CssomRule const& rule)
{
    std::string out;
    write_rule(rule, out, 0);
    return out;
}

std::string sheet_text(CssomSheet const& sheet)
{
    std::string out;
    for (RulePtr const& rule : sheet.rules) {
        write_rule(*rule, out, 0);
        out += '\n';
    }
    return out;
}

// The declarations an at-rule's block holds (the parser hands them over as
// runs of nested declarations).
std::vector<css::Declaration> block_declarations(css::AtRule const& at)
{
    std::vector<css::Declaration> declarations;
    for (css::Rule const& child : at.child_rules) {
        if (child.is_nested_declarations()) {
            for (css::Declaration const& declaration : child.nested_declarations().declarations)
                declarations.push_back(declaration);
        }
    }
    return declarations;
}

css::SelectorList const& any_parent()
{
    static css::SelectorList const list = *css::parse_selector_list(css::parse_component_value_list("*"));
    return list;
}

// What a rule is directly inside, of the two that make a style rule's
// selector relative and a run of declarations a rule of its own: a style
// rule, or an @scope block nearer than any style rule.
enum class Around : std::uint8_t {
    Nothing,
    Style,
    Scope,
};

Around around_of(CssomRule const* parent)
{
    for (CssomRule const* above = parent; above; above = above->parent) {
        if (above->kind == RuleKind::Style)
            return Around::Style;
        if (above->kind == RuleKind::Scope)
            return Around::Scope;
    }
    return Around::Nothing;
}

// A nested style rule's selector as the object model writes it
// (css-nesting-1 §5): each selector of the list that opens with a
// combinator, or that writes no `&`, with `& ` in front.
std::string nested_selector_text(std::vector<css::ComponentValue> const& prelude)
{
    std::string out;
    std::size_t start = 0;
    auto const one = [&](std::size_t from, std::size_t to) {
        std::vector<css::ComponentValue> const part(prelude.begin() + static_cast<std::ptrdiff_t>(from),
            prelude.begin() + static_cast<std::ptrdiff_t>(to));
        std::string const text = tidy(part);
        if (!out.empty())
            out += ", ";
        bool const leads = !text.empty() && (text.front() == '>' || text.front() == '+' || text.front() == '~');
        if (leads || !css::selector_writes_nesting(part))
            out += "& ";
        out += text;
    };
    for (std::size_t i = 0; i < prelude.size(); ++i) {
        if (!prelude[i].is_token(css::Token::Type::Comma))
            continue;
        one(start, i);
        start = i + 1;
    }
    one(start, prelude.size());
    return out;
}

// Whether a style rule's selector is valid where the rule is, and how the
// object model writes it.
std::optional<std::string> style_prelude(std::vector<css::ComponentValue> const& prelude, Around around)
{
    switch (around) {
    case Around::Style:
        if (!css::parse_nested_selector_list(prelude, any_parent()))
            return std::nullopt;
        return nested_selector_text(prelude);
    case Around::Scope:
        if (!css::parse_scoped_selector_list(prelude))
            return std::nullopt;
        return tidy(prelude);
    case Around::Nothing:
        break;
    }
    if (!css::parse_selector_list(prelude))
        return std::nullopt;
    return tidy(prelude);
}

// An @scope rule's prelude as the object model writes it, "(start) to
// (end)" with either part left out when the rule has none; nothing for a
// prelude that is not one.
std::optional<std::string> scope_prelude(std::vector<css::ComponentValue> const& prelude, Around around)
{
    if (!css::parse_scope_boundaries(prelude, around == Around::Style ? &any_parent() : nullptr, around == Around::Scope))
        return std::nullopt;
    std::string out;
    for (css::ComponentValue const& value : prelude) {
        if (value.is_block()) {
            if (!out.empty())
                out += ' ';
            out += "(" + tidy(value.block().values) + ")";
        } else if (value.is_token(css::Token::Type::Ident)) {
            if (!out.empty())
                out += ' ';
            out += "to";
        }
    }
    return out;
}

// A CSS string, written out (CSSOM §2.1, "serialize a string").
std::string css_string(std::string_view text)
{
    std::string out = "\"";
    for (char const c : text) {
        if (c == '"' || c == '\\')
            out += '\\';
        out += c;
    }
    out += '"';
    return out;
}

// An @import rule's prelude as the object model writes it (css-cascade-5
// §8.1): the address as a url() of a string, then its layer, its support
// condition, its scope and its media queries, those it has.
std::string import_prelude_text(css::ImportPrelude const& read, std::string const& media)
{
    std::string out = "url(" + css_string(read.url) + ")";
    if (read.layer)
        out += read.layer->empty() ? " layer" : " layer(" + *read.layer + ")";
    if (read.supports)
        out += " supports(" + tidy(*read.supports) + ")";
    if (read.scope)
        out += read.scope->empty() ? " scope" : " scope(" + tidy(*read.scope) + ")";
    if (!media.empty())
        out += " " + media;
    return out;
}

std::optional<css::ImportPrelude> import_prelude_of(CssomRule const& rule)
{
    return css::parse_import_prelude(css::parse_component_value_list(rule.prelude));
}

// A parsed rule as the object model holds it, or null for one it does not
// show: an invalid selector, an at-rule no engine knows, @charset.
// `around` says what the rule is directly inside.
RulePtr read_rule(css::Rule const& rule, CssomRule* parent, Around around)
{
    auto made = std::make_shared<CssomRule>();
    made->parent = parent;
    if (rule.is_nested_declarations()) {
        if (around == Around::Nothing || rule.nested_declarations().declarations.empty())
            return nullptr;
        made->kind = RuleKind::NestedDeclarations;
        made->declarations = rule.nested_declarations().declarations;
        return made;
    }
    if (rule.is_qualified()) {
        css::QualifiedRule const& qualified = rule.qualified();
        if (parent && parent->kind == RuleKind::Keyframes) {
            made->kind = RuleKind::Keyframe;
            made->prelude = tidy(qualified.prelude);
            made->declarations = qualified.declarations;
            return made;
        }
        std::optional<std::string> prelude = style_prelude(qualified.prelude, around);
        if (!prelude)
            return nullptr;
        made->kind = RuleKind::Style;
        made->prelude = std::move(*prelude);
        made->declarations = qualified.declarations;
        for (css::Rule const& child : qualified.child_rules) {
            if (RulePtr read = read_rule(child, made.get(), Around::Style))
                made->rules.push_back(std::move(read));
        }
        return made;
    }
    css::AtRule const& at = rule.at_rule();
    made->name = lowered(at.name);
    made->prelude = tidy(at.prelude);
    std::string const& name = made->name;
    auto const children = [&] {
        Around const inside = made->kind == RuleKind::Scope ? Around::Scope : around;
        for (css::Rule const& child : at.child_rules) {
            if (RulePtr read = read_rule(child, made.get(), inside))
                made->rules.push_back(std::move(read));
        }
    };
    if (name == "media" || name == "supports" || name == "container" || name == "scope" || name == "starting-style") {
        if (!at.has_block)
            return nullptr;
        // An @container whose prelude does not parse is dropped, as the
        // cascade drops it (css-conditional-5 §3).
        if (name == "container") {
            if (!css::parse_container_prelude(at.prelude))
                return nullptr;
            made->prelude = container_prelude_text(at.prelude);
        }
        made->kind = name == "media" ? RuleKind::Media
            : name == "supports"     ? RuleKind::Supports
            : name == "container"    ? RuleKind::Container
            : name == "scope"        ? RuleKind::Scope
                                     : RuleKind::StartingStyle;
        // An @scope whose prelude is not one is dropped, as the cascade
        // drops it (css-cascade-6 §3.5.2).
        if (name == "scope") {
            std::optional<std::string> prelude = scope_prelude(at.prelude, around);
            if (!prelude)
                return nullptr;
            made->prelude = std::move(*prelude);
        }
        children();
        return made;
    }
    if (name == "layer") {
        // A statement names one layer or more, a block one or none
        // (css-cascade-5 §6.4.1); anything else is no rule.
        std::optional<std::vector<std::string>> const names = css::layer_rule_names(at.prelude);
        if (!names || (at.has_block ? names->size() > 1 : names->empty()))
            return nullptr;
        made->prelude.clear();
        for (std::string const& one : *names)
            made->prelude += (made->prelude.empty() ? "" : ", ") + one;
        made->kind = at.has_block ? RuleKind::LayerBlock : RuleKind::LayerStatement;
        if (at.has_block)
            children();
        return made;
    }
    if (name == "keyframes" || name == "-webkit-keyframes") {
        if (!at.has_block)
            return nullptr;
        made->kind = RuleKind::Keyframes;
        for (css::Rule const& child : at.child_rules) {
            if (child.is_qualified()) {
                if (RulePtr read = read_rule(child, made.get(), Around::Nothing))
                    made->rules.push_back(std::move(read));
            }
        }
        return made;
    }
    struct Declared {
        std::string_view name;
        RuleKind kind;
    };
    static constexpr Declared declared[] = {
        { "font-face", RuleKind::FontFace },
        { "page", RuleKind::Page },
        { "counter-style", RuleKind::CounterStyle },
        { "property", RuleKind::Property },
        { "font-palette-values", RuleKind::FontPaletteValues },
    };
    for (Declared const& entry : declared) {
        if (name == entry.name) {
            if (!at.has_block)
                return nullptr;
            made->kind = entry.kind;
            made->declarations = block_declarations(at);
            // An @counter-style rule (css-counter-styles-3 §3): a name no
            // rule may have makes none; a descriptor whose value it does
            // not take is not in the rule, and the ones that are, are
            // written in their canonical form, each once.
            if (entry.kind == RuleKind::CounterStyle) {
                std::vector<css::ComponentValue> const prelude = significant_values(at.prelude);
                if (prelude.size() != 1 || !prelude[0].is_token(css::Token::Type::Ident)
                    || !css::counter_style_name_is_valid(prelude[0].token().value, true))
                    return nullptr;
                made->prelude = css::serialize_identifier(css::counter_style_name(prelude[0].token().value));
                made->declarations = counter_style_descriptors(made->declarations);
            }
            // An @property rule that registers nothing is no rule at all
            // (css-properties-values-api-1 §3): it is left out of the sheet.
            if (entry.kind == RuleKind::Property) {
                std::vector<css::ComponentValue> const prelude = significant_values(at.prelude);
                if (prelude.size() != 1 || !prelude[0].is_token(css::Token::Type::Ident) || !prelude[0].token().value.starts_with("--")
                    || !css::property_rule_registration(prelude[0].token().value, made->declarations, css::plain_value_readers()))
                    return nullptr;
            }
            return made;
        }
    }
    // @position-try --name { … } (css-anchor-position-1 §4.3): the
    // declarations a fallback may set, none of them !important.
    if (name == "position-try") {
        std::vector<css::ComponentValue> const prelude = significant_values(at.prelude);
        if (!at.has_block || prelude.size() != 1 || !prelude[0].is_token(css::Token::Type::Ident) || !prelude[0].token().value.starts_with("--"))
            return nullptr;
        made->kind = RuleKind::PositionTry;
        for (css::Declaration& declaration : block_declarations(at)) {
            if (!declaration.important && css::position_try_property(declaration.name))
                made->declarations.push_back(std::move(declaration));
        }
        return made;
    }
    if (around == Around::Nothing && !at.has_block && (name == "import" || name == "namespace")) {
        made->kind = name == "import" ? RuleKind::Import : RuleKind::Namespace;
        if (made->kind == RuleKind::Import) {
            std::optional<css::ImportPrelude> const read = css::parse_import_prelude(at.prelude);
            if (!read)
                return nullptr;
            made->prelude = import_prelude_text(*read, tidy(read->media));
        }
        return made;
    }
    if (name == "font-feature-values" && at.has_block) {
        made->kind = RuleKind::FontFeatureValues;
        return made;
    }
    return nullptr;
}

std::vector<RulePtr> read_rules(std::string_view text)
{
    std::vector<RulePtr> rules;
    css::Stylesheet const sheet = css::parse_stylesheet(text);
    for (css::Rule const& rule : sheet.rules) {
        if (RulePtr read = read_rule(rule, nullptr, Around::Nothing))
            rules.push_back(std::move(read));
    }
    return rules;
}

// --- The objects ------------------------------------------------------------------------

class SheetObject;
class RuleObject;

// What a CSSStyleSheet stands for: a sheet of an element, or one a script
// made (CSSOM §6.1.2's constructed flag), whose rules the cascade reads
// once changed through here.
class SheetObject final : public js::Object {
public:
    SheetObject(js::Object* prototype, js::RealmRecord& the_record)
        : Object(prototype, Class::Host)
        , record(&the_record)
    {
    }
    js::RealmRecord* record;
    std::shared_ptr<CssomSheet> model = std::make_shared<CssomSheet>();
    std::shared_ptr<dom::ScriptedSheet> state = std::make_shared<dom::ScriptedSheet>();
    NodeWrapper* owner = nullptr; // the element, for a sheet of one
    bool constructed = false;
    std::string constructed_media;
    std::string href;
    // A link's sheet: whether its text was asked for here, and whether a
    // script may read it (it came from the document's own origin).
    bool link_asked = false;
    bool link_readable = false;
    js::Object* rule_list = nullptr; // cssRules, the same object every time
    std::unordered_map<CssomRule const*, RuleObject*> rule_objects;

    js::RealmRecord* home_realm() const override { return record; }
    void trace(js::Tracer& tracer) override;
};

class RuleObject final : public js::Object {
public:
    RuleObject(js::Object* prototype, js::RealmRecord& the_record, RulePtr the_rule, SheetObject* the_sheet)
        : Object(prototype, Class::Host)
        , record(&the_record)
        , rule(std::move(the_rule))
        , sheet(the_sheet)
    {
    }
    js::RealmRecord* record;
    RulePtr rule;
    SheetObject* sheet; // null once the rule is taken out of it
    js::Object* style = nullptr;
    js::Object* rule_list = nullptr;
    js::Object* media = nullptr;

    js::RealmRecord* home_realm() const override { return record; }
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(record);
        tracer.visit(sheet);
        tracer.visit(style);
        tracer.visit(rule_list);
        tracer.visit(media);
    }
};

void SheetObject::trace(js::Tracer& tracer)
{
    Object::trace(tracer);
    tracer.visit(record);
    tracer.visit(owner);
    tracer.visit(rule_list);
    for (auto const& [rule, object] : rule_objects)
        tracer.visit(object);
}

// CSSRuleList: the live list of a sheet's rules or a rule's.
class RuleListObject final : public js::Object {
public:
    RuleListObject(js::Object* prototype, js::RealmRecord& the_record, SheetObject* the_sheet, RuleObject* the_rule)
        : Object(prototype, Class::Host)
        , record(&the_record)
        , sheet(the_sheet)
        , rule(the_rule)
    {
        mark_uncacheable();
    }
    js::RealmRecord* record;
    SheetObject* sheet; // the sheet's own list, or
    RuleObject* rule; // a rule's

    std::vector<RulePtr> const* rules() const
    {
        if (rule)
            return &rule->rule->rules;
        return sheet ? &sheet->model->rules : nullptr;
    }
    js::RealmRecord* home_realm() const override { return record; }
    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const& key) const override;
    std::optional<js::Value> get(js::Interpreter&, js::PropertyKey const&, js::Value const& receiver) override;
    std::vector<js::PropertyKey> own_keys() const override;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(record);
        tracer.visit(sheet);
        tracer.visit(rule);
    }
};

// MediaList over a sheet's media or a media rule's condition.
class MediaListObject final : public js::Object {
public:
    MediaListObject(js::Object* prototype, js::RealmRecord& the_record, SheetObject* the_sheet, RuleObject* the_rule)
        : Object(prototype, Class::Host)
        , record(&the_record)
        , sheet(the_sheet)
        , rule(the_rule)
    {
    }
    js::RealmRecord* record;
    SheetObject* sheet;
    RuleObject* rule;
    js::RealmRecord* home_realm() const override { return record; }
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(record);
        tracer.visit(sheet);
        tracer.visit(rule);
    }
};

// StyleSheetList: document.styleSheets, a snapshot of the sheets in order.
class SheetListObject final : public js::Object {
public:
    SheetListObject(js::Object* prototype, js::RealmRecord& the_record)
        : Object(prototype, Class::Host)
        , record(&the_record)
    {
        mark_uncacheable();
    }
    js::RealmRecord* record;
    std::vector<SheetObject*> sheets;
    js::RealmRecord* home_realm() const override { return record; }
    std::optional<js::PropertyDescriptor> get_own_property(js::PropertyKey const& key) const override
    {
        if (key.is_index()) {
            if (key.as_index() < sheets.size())
                return js::PropertyDescriptor::data(js::Value::object(sheets[key.as_index()]), js::Enumerable);
            return std::nullopt;
        }
        return Object::get_own_property(key);
    }
    std::optional<js::Value> get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver) override
    {
        if (key.is_index())
            return key.as_index() < sheets.size() ? js::Value::object(sheets[key.as_index()]) : js::Value::undefined();
        return Object::get(interpreter, key, receiver);
    }
    std::vector<js::PropertyKey> own_keys() const override
    {
        std::vector<js::PropertyKey> keys;
        for (std::uint32_t i = 0; i < sheets.size(); ++i)
            keys.push_back(js::PropertyKey::index(i));
        for (js::PropertyKey const& key : Object::own_keys())
            keys.push_back(key);
        return keys;
    }
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(record);
        for (SheetObject* sheet : sheets)
            tracer.visit(sheet);
    }
};

Realm::Internals& internals_from(js::RealmRecord* record)
{
    return static_cast<Realm*>(record->host_defined)->internals();
}


// A change through the object model: the sheet is written again for the
// cascade, and the page restyled.
void changed(SheetObject& sheet)
{
    std::shared_ptr<CssomSheet> const model = sheet.model;
    sheet.state->write = [model] { return sheet_text(*model); };
    sheet.state->touch();
    Realm::Internals& internals = internals_from(sheet.record);
    ++internals.mutations;
    // The shadow trees that adopted the sheet are styled again: a tree's
    // sheets are read when its root says they changed.
    for (auto const& [owner, held] : internals.document->adopted_sheets) {
        if (owner->is_shadow_root() && std::find(held.begin(), held.end(), sheet.state) != held.end())
            const_cast<dom::Node*>(owner)->mark_style_subtree();
    }
}

void changed(RuleObject& rule)
{
    rule.rule->declarations_stamp = 0;
    unwritten(rule.rule.get());
    if (rule.sheet)
        changed(*rule.sheet);
}

RuleObject* rule_object(Realm::Internals& in, SheetObject* sheet, RulePtr const& rule)
{
    if (sheet) {
        if (auto const found = sheet->rule_objects.find(rule.get()); found != sheet->rule_objects.end())
            return found->second;
    }
    js::Interpreter::Roots const roots(in.interpreter);
    if (sheet)
        in.interpreter.root(js::Value::object(sheet));
    auto* object = in.interpreter.heap().allocate<RuleObject>(in.prototype(interface_of(rule->kind)), *in.realm_record, rule, sheet);
    if (sheet)
        sheet->rule_objects.emplace(rule.get(), object);
    return object;
}

std::optional<js::PropertyDescriptor> RuleListObject::get_own_property(js::PropertyKey const& key) const
{
    if (key.is_index()) {
        std::vector<RulePtr> const* list = rules();
        if (!list || key.as_index() >= list->size())
            return std::nullopt;
        js::Heap::NoCollect const guard(*heap());
        RuleObject* object = rule_object(internals_from(record), rule ? rule->sheet : sheet, (*list)[key.as_index()]);
        return js::PropertyDescriptor::data(js::Value::object(object), js::Enumerable);
    }
    return Object::get_own_property(key);
}

std::optional<js::Value> RuleListObject::get(js::Interpreter& interpreter, js::PropertyKey const& key, js::Value const& receiver)
{
    if (key.is_index()) {
        std::vector<RulePtr> const* list = rules();
        if (!list || key.as_index() >= list->size())
            return js::Value::undefined();
        return js::Value::object(rule_object(internals_from(record), rule ? rule->sheet : sheet, (*list)[key.as_index()]));
    }
    return Object::get(interpreter, key, receiver);
}

std::vector<js::PropertyKey> RuleListObject::own_keys() const
{
    std::vector<js::PropertyKey> keys;
    if (std::vector<RulePtr> const* list = rules()) {
        for (std::uint32_t i = 0; i < list->size(); ++i)
            keys.push_back(js::PropertyKey::index(i));
    }
    for (js::PropertyKey const& key : Object::own_keys())
        keys.push_back(key);
    return keys;
}

js::Object* rule_list(Realm::Internals& in, SheetObject* sheet, RuleObject* rule)
{
    js::Object*& kept = rule ? rule->rule_list : sheet->rule_list;
    if (!kept) {
        js::Interpreter::Roots const roots(in.interpreter);
        in.interpreter.root(js::Value::object(rule ? static_cast<js::Object*>(rule) : sheet));
        kept = in.interpreter.heap().allocate<RuleListObject>(in.prototype("CSSRuleList"), *in.realm_record, rule ? nullptr : sheet, rule);
    }
    return kept;
}

// A rule taken out of its sheet keeps its object, with no sheet or parent.
void forget(SheetObject* sheet, CssomRule const& rule)
{
    if (!sheet)
        return;
    if (auto const found = sheet->rule_objects.find(&rule); found != sheet->rule_objects.end()) {
        found->second->sheet = nullptr;
        sheet->rule_objects.erase(found);
    }
    for (RulePtr const& child : rule.rules)
        forget(sheet, *child);
}

// insertRule (CSSOM §6.1.3, "insert a CSS rule"): one rule from the text,
// at the index, under the rules' own order: @import and @namespace first,
// nothing else before them. Throws as the object model says and answers
// nothing then.
std::optional<std::uint32_t> insert_rule(Realm::Internals& in, std::vector<RulePtr>& rules, CssomRule* parent,
    std::string const& text, double index_number, bool constructed)
{
    if (index_number < 0 || index_number > static_cast<double>(rules.size())) {
        in.throw_dom_exception("IndexSizeError", "The index provided (" + std::to_string(static_cast<long long>(index_number))
                + ") is larger than the maximum index (" + std::to_string(rules.size()) + ").");
        return std::nullopt;
    }
    auto const index = static_cast<std::size_t>(index_number);
    Around const around = around_of(parent);
    RulePtr made;
    if (around != Around::Nothing) {
        // A rule nested in a style rule or an @scope, or a run of declarations.
        css::Stylesheet const wrapped = css::parse_stylesheet("x{" + text + "}");
        if (wrapped.rules.size() == 1 && wrapped.rules[0].is_qualified()) {
            css::QualifiedRule const& outer = wrapped.rules[0].qualified();
            if (outer.child_rules.size() == 1 && outer.declarations.empty())
                made = read_rule(outer.child_rules[0], parent, around);
            else if (outer.child_rules.empty() && !outer.declarations.empty()) {
                made = std::make_shared<CssomRule>();
                made->kind = RuleKind::NestedDeclarations;
                made->parent = parent;
                made->declarations = outer.declarations;
            }
        }
    } else {
        css::Stylesheet const parsed = css::parse_stylesheet(text);
        if (parsed.rules.size() == 1)
            made = read_rule(parsed.rules[0], parent, Around::Nothing);
    }
    if (!made) {
        in.throw_dom_exception("SyntaxError", "Failed to parse the rule '" + text + "'.");
        return std::nullopt;
    }
    // (Its text is held as read, as written again and as the cascade has it.)
    made->held = in.interpreter.heap().hold_outside(sizeof(CssomRule) + text.size() * 8);
    bool const early = made->kind == RuleKind::Import || made->kind == RuleKind::Namespace;
    if (made->kind == RuleKind::Import && constructed) {
        in.throw_dom_exception("SyntaxError", "Can't insert @import rules into a constructed stylesheet.");
        return std::nullopt;
    }
    if (!parent) {
        // The rules' own order (CSSOM §6.4, css-cascade-5 §6.4.1): the
        // imports, then the namespaces, then everything else, with @layer
        // statements anywhere among them.
        auto const stage = [](CssomRule const& rule) {
            return rule.kind == RuleKind::Import ? 0 : rule.kind == RuleKind::Namespace ? 1 : rule.kind == RuleKind::LayerStatement ? -1 : 2;
        };
        int const mine = stage(*made);
        bool misplaced = false;
        if (mine >= 0) {
            for (std::size_t i = 0; i < rules.size() && !misplaced; ++i) {
                int const other = stage(*rules[i]);
                if (other < 0)
                    continue;
                misplaced = i < index ? other > mine : other < mine;
            }
        }
        if (misplaced) {
            in.throw_dom_exception("HierarchyRequestError", "Failed to insert the rule.");
            return std::nullopt;
        }
    } else if (early) {
        in.throw_dom_exception("HierarchyRequestError", "Failed to insert the rule.");
        return std::nullopt;
    }
    rules.insert(rules.begin() + static_cast<std::ptrdiff_t>(index), std::move(made));
    return static_cast<std::uint32_t>(index);
}

bool delete_rule(Realm::Internals& in, std::vector<RulePtr>& rules, SheetObject* sheet, double index_number)
{
    if (index_number < 0 || index_number >= static_cast<double>(rules.size())) {
        in.throw_dom_exception("IndexSizeError", "The index provided (" + std::to_string(static_cast<long long>(index_number))
                + ") is larger than the maximum index (" + std::to_string(rules.empty() ? 0 : rules.size() - 1) + ").");
        return false;
    }
    auto const index = static_cast<std::size_t>(index_number);
    forget(sheet, *rules[index]);
    rules.erase(rules.begin() + static_cast<std::ptrdiff_t>(index));
    return true;
}

// --- A sheet of an element -----------------------------------------------------------------

std::string element_sheet_text(dom::Element const& element)
{
    std::string text;
    for (dom::Node const* child : element.children()) {
        if (child->is_text())
            text += static_cast<dom::Text const*>(child)->data;
    }
    return text;
}

bool is_stylesheet_link(dom::Element const& element)
{
    if (!element.is_html("link"))
        return false;
    dom::Attr const* rel = element.find_attribute("rel");
    if (!rel)
        return false;
    bool stylesheet = false;
    std::string const lower = lowered(rel->value);
    std::size_t start = 0;
    while (start < lower.size()) {
        std::size_t const end = lower.find_first_of(" \t\n\r\f", start);
        std::string_view const token = std::string_view(lower).substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (token == "stylesheet")
            stylesheet = true;
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    // A link written disabled carries no sheet at all (HTML §4.6.7).
    return stylesheet && element.find_attribute("href") && !element.find_attribute("disabled");
}

bool carries_sheet(dom::Element const& element)
{
    if (!element.is_connected())
        return false;
    if (element.is_html("style") || element.is_svg("style")) {
        dom::Attr const* type = element.find_attribute("type");
        return !type || type->value.empty() || lowered(type->value) == "text/css";
    }
    return is_stylesheet_link(element);
}

SheetObject* sheet_object(Realm::Internals& in, dom::Element& element)
{
    if (!carries_sheet(element))
        return nullptr;
    NodeWrapper& wrapper = wrapper_for(in, element);
    bool const style = !element.is_html("link");
    if (js::Object* kept = wrapper.same_object("sheet")) {
        auto* sheet = static_cast<SheetObject*>(kept);
        // A <style> whose text was rewritten carries a new sheet: what the
        // object model did to the old one is gone with it.
        if (style) {
            std::string text = element_sheet_text(element);
            if (text != sheet->state->source) {
                for (RulePtr const& rule : sheet->model->rules)
                    forget(sheet, *rule);
                sheet->model->rules = read_rules(text);
                sheet->state->source = std::move(text);
                sheet->state->changed = false;
                ++sheet->state->version;
            }
        }
        return sheet;
    }
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(&wrapper));
    auto* sheet = in.interpreter.heap().allocate<SheetObject>(in.prototype("CSSStyleSheet"), *in.realm_record);
    in.interpreter.root(js::Value::object(sheet));
    sheet->owner = &wrapper;
    if (style) {
        sheet->state->source = element_sheet_text(element);
        sheet->model->rules = read_rules(sheet->state->source);
    } else if (dom::Attr const* href = element.find_attribute("href")) {
        if (std::optional<net::Url> const url = net::parse_url(href->value, &in.url))
            sheet->href = url->serialize();
    }
    wrapper.keep_same_object("sheet", sheet);
    dom::Document& document = element.document();
    if (!document.scripted_sheet(element))
        document.scripted_sheets.emplace_back(&element, sheet->state);
    return sheet;
}

void collect_sheets(Realm::Internals& in, dom::Node& node, std::vector<SheetObject*>& out)
{
    if (node.is_element()) {
        auto& element = static_cast<dom::Element&>(node);
        if (element.is_html("style") || element.is_svg("style") || element.is_html("link")) {
            if (SheetObject* sheet = sheet_object(in, element))
                out.push_back(sheet);
            return;
        }
    }
    for (dom::Node* child : node.children())
        collect_sheets(in, *child, out);
}

// --- this checks ------------------------------------------------------------------------------

std::optional<SheetObject*> this_sheet(js::Interpreter& interpreter, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* sheet = dynamic_cast<SheetObject*>(this_value.as_object()))
            return sheet;
    }
    return interpreter.throw_type_error("Illegal invocation");
}

std::optional<RuleObject*> this_rule(js::Interpreter& interpreter, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* rule = dynamic_cast<RuleObject*>(this_value.as_object()))
            return rule;
    }
    return interpreter.throw_type_error("Illegal invocation");
}

// A link's sheet is read here when a script first asks for its rules: the
// text the page was styled from, had again from the host that keeps it,
// and read into rules a script may walk and change. One that came from
// another origin is left unread (CSSOM §6.1.3's origin-clean flag).
void read_link_sheet(Realm::Internals& in, SheetObject& sheet)
{
    if (sheet.href.empty() || sheet.constructed || sheet.link_asked)
        return;
    sheet.link_asked = true;
    std::optional<net::Url> const url = net::parse_url(sheet.href);
    if (!url || !in.hooks.fetch_resource)
        return;
    std::string nonce;
    if (sheet.owner && !sheet.owner->detached()) {
        if (dom::Attr const* const given = static_cast<dom::Element const&>(sheet.owner->node()).find_attribute("nonce"))
            nonce = given->value;
    }
    net::ResourceRequest request;
    request.destination = "style";
    net::FetchResult const result = in.hooks.fetch_resource(*url, request, in.request_guard(net::ResourceKind::Stylesheet, nonce, false));
    if (!result.response || result.response->status != 200)
        return;
    net::Url const& from = result.response->final_url;
    std::string const mine = in.origin_url.serialize_origin();
    // (Its own from end to end: an address of another origin on the way there
    // makes the sheet that one's.)
    bool const own = (from.serialize_origin() == mine || url->scheme == "data") && (url->scheme == "data" || url->serialize_origin() == mine)
        && !result.response->left_origin && !(in.sandbox_flags & sandboxing::origin);
    if (!own && !(in.hooks.extension_host_access && in.hooks.extension_host_access(from)))
        return;
    std::string const* const type = net::find_header(result.response->headers, "Content-Type");
    sheet.state->source = css::decode_stylesheet(result.response->body, type ? *type : std::string_view(), in.document->encoding);
    sheet.model->rules = read_rules(sheet.state->source);
    sheet.link_readable = true;
}

// A sheet whose rules a script may not read: a link's from another origin.
bool rules_readable(Realm::Internals& in, SheetObject& sheet)
{
    read_link_sheet(in, sheet);
    return sheet.href.empty() || sheet.constructed || sheet.link_readable;
}

// The declarations of a rule, for its CSSStyleDeclaration.
class RuleDeclarations final : public DeclarationStore {
public:
    RuleDeclarations(RulePtr the_rule, RuleObject* the_object)
        : rule(std::move(the_rule))
        , object(the_object)
    {
    }
    std::vector<css::Declaration> read() const override { return rule->declarations; }
    void write(std::vector<css::Declaration> declarations) override
    {
        rule->declarations = std::move(declarations);
        changed(*object);
    }
    std::uint64_t stamp() const override
    {
        static std::atomic<std::uint64_t> last { 0 };
        if (rule->declarations_stamp == 0)
            rule->declarations_stamp = ++last;
        return rule->declarations_stamp;
    }
    RulePtr rule;
    RuleObject* object; // kept alive by the declaration's owner_rule
};

std::string media_text(MediaListObject const& list)
{
    if (list.rule && list.rule->rule->kind == RuleKind::Import) {
        std::optional<css::ImportPrelude> const read = import_prelude_of(*list.rule->rule);
        return read ? tidy(read->media) : std::string();
    }
    if (list.rule)
        return list.rule->rule->prelude;
    if (!list.sheet)
        return {};
    if (list.sheet->constructed)
        return list.sheet->constructed_media;
    if (dom::Element const* owner = list.sheet->owner && !list.sheet->owner->detached() ? static_cast<dom::Element const*>(&list.sheet->owner->node()) : nullptr) {
        if (dom::Attr const* media = owner->find_attribute("media"))
            return media->value;
    }
    return {};
}

void set_media_text(Realm::Internals& in, MediaListObject& list, std::string text)
{
    if (list.rule && list.rule->rule->kind == RuleKind::Import) {
        if (std::optional<css::ImportPrelude> const read = import_prelude_of(*list.rule->rule)) {
            list.rule->rule->prelude = import_prelude_text(*read, text);
            changed(*list.rule);
        }
        return;
    }
    if (list.rule) {
        list.rule->rule->prelude = std::move(text);
        changed(*list.rule);
        return;
    }
    if (!list.sheet)
        return;
    if (list.sheet->constructed) {
        list.sheet->constructed_media = std::move(text);
        changed(*list.sheet);
        return;
    }
    if (list.sheet->owner && !list.sheet->owner->detached())
        set_attribute(in, static_cast<dom::Element&>(list.sheet->owner->node()), "media", std::move(text));
}

std::vector<std::string> media_items(std::string const& text)
{
    std::vector<std::string> items;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t const comma = text.find(',', start);
        std::string item = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        std::size_t const first = item.find_first_not_of(" \t\n\r\f");
        std::size_t const last = item.find_last_not_of(" \t\n\r\f");
        if (first != std::string::npos)
            items.push_back(item.substr(first, last - first + 1));
        if (comma == std::string::npos)
            break;
        start = comma + 1;
    }
    return items;
}

js::Object* media_list(Realm::Internals& in, SheetObject* sheet, RuleObject* rule)
{
    js::Interpreter::Roots const roots(in.interpreter);
    in.interpreter.root(js::Value::object(rule ? static_cast<js::Object*>(rule) : sheet));
    return in.interpreter.heap().allocate<MediaListObject>(in.prototype("MediaList"), *in.realm_record, sheet, rule);
}

std::optional<MediaListObject*> this_media(js::Interpreter& interpreter, js::Value const& this_value)
{
    if (this_value.is_object()) {
        if (auto* list = dynamic_cast<MediaListObject*>(this_value.as_object()))
            return list;
    }
    return interpreter.throw_type_error("Illegal invocation");
}

// replace()/replaceSync() (CSSOM §6.1.3): a constructed sheet's rules from
// text, its @import rules left out.
void replace_rules(SheetObject& sheet, std::string const& text)
{
    for (RulePtr const& rule : sheet.model->rules)
        forget(&sheet, *rule);
    std::vector<RulePtr> rules = read_rules(text);
    std::erase_if(rules, [](RulePtr const& rule) { return rule->kind == RuleKind::Import; });
    sheet.model->rules = std::move(rules);
    changed(sheet);
}

// --- adoptedStyleSheets ---------------------------------------------------------------------

// An observable array (WebIDL §3.10.24) of a document's or a shadow root's
// adopted sheets: a proxy over a plain array, whose handler — this — checks
// each sheet put in it and hands the document the list as it now is, so
// that push(), splice() and an index written count as assigning the whole.
class AdoptedSheetsHandler final : public js::Object {
public:
    AdoptedSheetsHandler(js::Object* prototype, NodeWrapper& the_root, js::ArrayObject& the_backing)
        : Object(prototype, Class::Host)
        , root(&the_root)
        , backing(&the_backing)
    {
    }
    NodeWrapper* root;
    js::ArrayObject* backing;
    void trace(js::Tracer& tracer) override
    {
        Object::trace(tracer);
        tracer.visit(root);
        tracer.visit(backing);
    }
};

// A value that may be one of the sheets: a CSSStyleSheet a script made.
Native check_adoptable(Realm::Internals& in, js::Value const& value)
{
    auto* const sheet = value.is_object() ? dynamic_cast<SheetObject*>(value.as_object()) : nullptr;
    if (sheet == nullptr)
        return in.interpreter.throw_type_error("Failed to set an indexed property on 'adoptedStyleSheets': Failed to convert value to 'CSSStyleSheet'.");
    if (!sheet->constructed)
        return in.throw_dom_exception("NotAllowedError", "Failed to set an indexed property on 'adoptedStyleSheets': Can't adopt non-constructed stylesheets.");
    return js::Value::undefined();
}

// The document takes the sheets the array holds now, in order.
void adopted_sheets_changed(Realm::Internals& in, AdoptedSheetsHandler& handler)
{
    if (handler.root->detached())
        return;
    std::vector<std::shared_ptr<dom::ScriptedSheet>> states;
    for (std::uint32_t i = 0; i < handler.backing->length(); ++i) {
        js::Value const item = handler.backing->element(i);
        auto* const sheet = item.is_object() ? dynamic_cast<SheetObject*>(item.as_object()) : nullptr;
        if (sheet == nullptr)
            continue;
        // Written once: a sheet a hundred roots adopt is the same text for
        // each, until a rule of it changes.
        if (!sheet->state->write) {
            sheet->state->write = [model = sheet->model] { return sheet_text(*model); };
            sheet->state->touch();
        }
        states.push_back(sheet->state);
    }
    dom::Node& root = handler.root->node();
    dom::Document& document = root.type() == dom::NodeType::Document ? static_cast<dom::Document&>(root) : root.document();
    document.adopted_sheets[&root] = std::move(states);
    // A shadow tree's sheets are read by the styles themselves.
    if (root.is_shadow_root())
        root.mark_style_subtree();
    ++in.mutations;
}

AdoptedSheetsHandler* adopted_handler_of(js::Interpreter& interp, js::Value const& this_value)
{
    auto* const handler = this_value.is_object() ? dynamic_cast<AdoptedSheetsHandler*>(this_value.as_object()) : nullptr;
    if (handler == nullptr)
        interp.throw_type_error("Illegal invocation");
    return handler;
}

// The handler's traps: set and defineProperty check a sheet put at an
// index, and every change that can move the list hands it on.
Native adopted_set(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    AdoptedSheetsHandler* const handler = adopted_handler_of(interp, this_value);
    if (handler == nullptr)
        return std::nullopt;
    Realm::Internals& in = internals_of(interp);
    std::optional<js::PropertyKey> const key = interp.to_property_key(js::argument(args, 1));
    if (!key)
        return std::nullopt;
    js::Value const value = js::argument(args, 2);
    if (key->is_index() && !check_adoptable(in, value))
        return std::nullopt;
    std::optional<bool> const done = handler->backing->set(interp, *key, value, js::Value::object(handler->backing));
    if (!done)
        return std::nullopt;
    adopted_sheets_changed(in, *handler);
    return js::Value::boolean(*done);
}

Native adopted_define(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    AdoptedSheetsHandler* const handler = adopted_handler_of(interp, this_value);
    if (handler == nullptr)
        return std::nullopt;
    Realm::Internals& in = internals_of(interp);
    std::optional<js::PropertyKey> const key = interp.to_property_key(js::argument(args, 1));
    if (!key)
        return std::nullopt;
    std::optional<js::PropertyDescriptor> const descriptor = js::to_property_descriptor(interp, js::argument(args, 2));
    if (!descriptor)
        return std::nullopt;
    if (key->is_index()) {
        if (descriptor->is_accessor())
            return js::Value::boolean(false);
        if (!check_adoptable(in, descriptor->value.value_or(js::Value::undefined())))
            return std::nullopt;
    }
    bool const done = handler->backing->define_own_property(*key, *descriptor);
    adopted_sheets_changed(in, *handler);
    return js::Value::boolean(done);
}

Native adopted_delete(js::Interpreter& interp, js::Value const& this_value, Args args)
{
    AdoptedSheetsHandler* const handler = adopted_handler_of(interp, this_value);
    if (handler == nullptr)
        return std::nullopt;
    std::optional<js::PropertyKey> const key = interp.to_property_key(js::argument(args, 1));
    if (!key)
        return std::nullopt;
    bool const done = handler->backing->delete_property(*key);
    adopted_sheets_changed(internals_of(interp), *handler);
    return js::Value::boolean(done);
}

// The node's array, made the first time it is asked for.
js::ProxyObject& adopted_array(Realm::Internals& in, NodeWrapper& wrapper)
{
    if (js::Object* const kept = wrapper.same_object("adoptedStyleSheets"))
        return static_cast<js::ProxyObject&>(*kept);
    js::Interpreter& interpreter = in.interpreter;
    js::Interpreter::Roots const roots(interpreter);
    js::Object* const traps = same_object(in, "AdoptedSheetsHandler", [&] {
        js::Object* const made = interpreter.heap().allocate<js::Object>(interpreter.intrinsics().object_prototype);
        interpreter.root(js::Value::object(made));
        define_operation(interpreter, *made, "set", 4, adopted_set);
        define_operation(interpreter, *made, "defineProperty", 3, adopted_define);
        define_operation(interpreter, *made, "deleteProperty", 2, adopted_delete);
        return made;
    });
    js::ArrayObject* const backing = interpreter.new_array();
    interpreter.root(js::Value::object(backing));
    auto* const handler = interpreter.heap().allocate<AdoptedSheetsHandler>(traps, wrapper, *backing);
    interpreter.root(js::Value::object(handler));
    auto* const proxy = interpreter.heap().allocate<js::ProxyObject>(backing, handler);
    wrapper.keep_same_object("adoptedStyleSheets", proxy);
    return *proxy;
}

} // namespace

// --- Entry points -------------------------------------------------------------------------------

js::Value style_sheet_of(Realm::Internals& in, dom::Element& element)
{
    SheetObject* sheet = sheet_object(in, element);
    return sheet ? js::Value::object(sheet) : js::Value::null();
}

js::Value style_sheet_list(Realm::Internals& in, dom::Document& document)
{
    std::vector<SheetObject*> sheets;
    collect_sheets(in, document, sheets);
    js::Interpreter::Roots const roots(in.interpreter);
    for (SheetObject* sheet : sheets)
        in.interpreter.root(js::Value::object(sheet));
    auto* list = in.interpreter.heap().allocate<SheetListObject>(in.prototype("StyleSheetList"), *in.realm_record);
    list->sheets = std::move(sheets);
    return js::Value::object(list);
}

void install_cssom(Realm::Internals& in)
{
    js::Interpreter& interpreter = in.interpreter;
    js::Heap::NoCollect const guard(interpreter.heap());
    js::Value const array_values = *interpreter.get(js::Value::object(interpreter.intrinsics().array_prototype),
        js::PropertyKey::symbol(interpreter.atoms().symbol_iterator));

    // StyleSheet and CSSStyleSheet (CSSOM §6.1.1, §6.1.2).
    js::Object* style_sheet = define_interface(in, "StyleSheet", nullptr);
    js::Object* css_style_sheet = define_interface(in, "CSSStyleSheet", style_sheet,
        [](js::Interpreter& interp, Args args, js::Object*) -> Native {
            Realm::Internals& internals = internals_of(interp);
            js::Value const options = js::argument(args, 0);
            if (!options.is_undefined() && !options.is_null() && !options.is_object())
                return interp.throw_type_error("Failed to construct 'CSSStyleSheet': The provided value is not of type 'CSSStyleSheetInit'.");
            std::string media;
            bool disabled = false;
            if (options.is_object()) {
                js::Interpreter::Roots const roots(interp);
                interp.root(options);
                std::optional<js::Value> const given_media = interp.get(options, interp.key("media"));
                if (!given_media)
                    return std::nullopt;
                if (!given_media->is_undefined()) {
                    if (given_media->is_object()) {
                        if (auto* list = dynamic_cast<MediaListObject*>(given_media->as_object()))
                            media = media_text(*list);
                    } else {
                        std::optional<std::string> text = internals.to_utf8(*given_media);
                        if (!text)
                            return std::nullopt;
                        media = std::move(*text);
                    }
                }
                std::optional<js::Value> const given_disabled = interp.get(options, interp.key("disabled"));
                if (!given_disabled)
                    return std::nullopt;
                disabled = interp.to_boolean(*given_disabled);
            }
            auto* sheet = interp.heap().allocate<SheetObject>(internals.prototype("CSSStyleSheet"), *internals.realm_record);
            sheet->constructed = true;
            sheet->constructed_media = std::move(media);
            sheet->state->disabled = disabled;
            sheet->state->changed = true;
            return js::Value::object(sheet);
        },
        0);

    define_getter(in, *style_sheet, "type", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        if (!this_sheet(interp, this_value))
            return std::nullopt;
        return internals_of(interp).string("text/css");
    });
    define_getter(in, *style_sheet, "href", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        return (*sheet)->href.empty() ? js::Value::null() : internals_of(interp).string((*sheet)->href);
    });
    define_getter(in, *style_sheet, "ownerNode", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        return (*sheet)->owner ? js::Value::object((*sheet)->owner) : js::Value::null();
    });
    define_getter(in, *style_sheet, "parentStyleSheet", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        if (!this_sheet(interp, this_value))
            return std::nullopt;
        return js::Value::null();
    });
    define_getter(in, *style_sheet, "title", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        if ((*sheet)->owner && !(*sheet)->owner->detached()) {
            if (dom::Attr const* title = static_cast<dom::Element&>((*sheet)->owner->node()).find_attribute("title"); title && !title->value.empty())
                return internals_of(interp).string(title->value);
        }
        return js::Value::null();
    });
    define_getter(in, *style_sheet, "media", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        return js::Value::object(media_list(internals_of(interp), *sheet, nullptr));
    });
    define_getter(
        in, *style_sheet, "disabled",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
            if (!sheet)
                return std::nullopt;
            return js::Value::boolean((*sheet)->state->disabled);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
            if (!sheet)
                return std::nullopt;
            bool const disabled = interp.to_boolean(js::argument(args, 0));
            if (disabled != (*sheet)->state->disabled) {
                (*sheet)->state->disabled = disabled;
                ++(*sheet)->state->version;
                ++internals_of(interp).mutations;
            }
            return js::Value::undefined();
        });

    define_getter(in, *css_style_sheet, "ownerRule", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        if (!this_sheet(interp, this_value))
            return std::nullopt;
        return js::Value::null();
    });
    for (std::string_view const name : { "cssRules", "rules" }) {
        define_getter(in, *css_style_sheet, name, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
            if (!sheet)
                return std::nullopt;
            if (!rules_readable(internals_of(interp), **sheet))
                return internals_of(interp).throw_dom_exception("SecurityError", "Failed to read the 'cssRules' property from 'CSSStyleSheet': Cannot access rules");
            return js::Value::object(rule_list(internals_of(interp), *sheet, nullptr));
        });
    }
    define_operation(interpreter, *css_style_sheet, "insertRule", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        std::optional<double> index = 0.0;
        if (args.size() > 1)
            index = interp.to_number(args[1]);
        if (!index)
            return std::nullopt;
        if (!rules_readable(internals, **sheet))
            return internals.throw_dom_exception("SecurityError", "Failed to execute 'insertRule' on 'CSSStyleSheet': Cannot access StyleSheet to insertRule");
        std::optional<std::uint32_t> const at = insert_rule(internals, (*sheet)->model->rules, nullptr, *text,
            std::isnan(*index) ? 0.0 : std::trunc(*index), (*sheet)->constructed);
        if (!at)
            return std::nullopt;
        changed(**sheet);
        return js::Value::number(*at);
    });
    define_operation(interpreter, *css_style_sheet, "deleteRule", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        if (!rules_readable(internals_of(interp), **sheet))
            return internals_of(interp).throw_dom_exception("SecurityError", "Failed to execute 'deleteRule' on 'CSSStyleSheet': Cannot access StyleSheet to deleteRule");
        if (!delete_rule(internals_of(interp), (*sheet)->model->rules, *sheet, std::isnan(*index) ? 0.0 : std::trunc(*index)))
            return std::nullopt;
        changed(**sheet);
        return js::Value::undefined();
    });
    // The legacy pair (CSSOM §6.1.3.1): addRule answers -1 whatever it does.
    define_operation(interpreter, *css_style_sheet, "addRule", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const selector = js::argument(args, 0).is_undefined() ? std::optional<std::string>("undefined") : internals.to_utf8(js::argument(args, 0));
        std::optional<std::string> const block = js::argument(args, 1).is_undefined() ? std::optional<std::string>("undefined") : internals.to_utf8(js::argument(args, 1));
        if (!selector || !block)
            return std::nullopt;
        double index = static_cast<double>((*sheet)->model->rules.size());
        if (!js::argument(args, 2).is_undefined()) {
            std::optional<double> const given = interp.to_number(args[2]);
            if (!given)
                return std::nullopt;
            index = std::isnan(*given) ? 0.0 : std::trunc(*given);
        }
        std::string const text = *selector + " { " + (block->empty() ? "" : *block + " ") + "}";
        if (!insert_rule(internals, (*sheet)->model->rules, nullptr, text, index, (*sheet)->constructed))
            return std::nullopt;
        changed(**sheet);
        return js::Value::number(-1);
    });
    define_operation(interpreter, *css_style_sheet, "removeRule", 0, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        if (!delete_rule(internals_of(interp), (*sheet)->model->rules, *sheet, std::isnan(*index) ? 0.0 : std::trunc(*index)))
            return std::nullopt;
        changed(**sheet);
        return js::Value::undefined();
    });
    define_operation(interpreter, *css_style_sheet, "replaceSync", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        if (!(*sheet)->constructed)
            return internals.throw_dom_exception("NotAllowedError", "Failed to execute 'replaceSync' on 'CSSStyleSheet': Can't call replaceSync on non-constructed CSSStyleSheets.");
        replace_rules(**sheet, *text);
        return js::Value::undefined();
    });
    define_promise_operation(interpreter, *css_style_sheet, "replace", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<SheetObject*> const sheet = this_sheet(interp, this_value);
        if (!sheet)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        if (!(*sheet)->constructed)
            return internals.throw_dom_exception("NotAllowedError", "Failed to execute 'replace' on 'CSSStyleSheet': Can't call replace on non-constructed CSSStyleSheets.");
        replace_rules(**sheet, *text);
        return resolved_promise(interp, this_value);
    });

    // StyleSheetList and CSSRuleList: item() and length, indexed, iterable
    // as WebIDL makes a list with an indexed getter.
    js::Object* sheet_list = define_interface(in, "StyleSheetList", nullptr);
    define_getter(in, *sheet_list, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* list = this_value.is_object() ? dynamic_cast<SheetListObject*>(this_value.as_object()) : nullptr;
        if (!list)
            return interp.throw_type_error("Illegal invocation");
        return js::Value::number(static_cast<double>(list->sheets.size()));
    });
    define_operation(interpreter, *sheet_list, "item", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        auto* list = this_value.is_object() ? dynamic_cast<SheetListObject*>(this_value.as_object()) : nullptr;
        if (!list)
            return interp.throw_type_error("Illegal invocation");
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        if (*index < 0 || *index >= static_cast<double>(list->sheets.size()) || std::isnan(*index))
            return js::Value::null();
        return js::Value::object(list->sheets[static_cast<std::size_t>(*index)]);
    });
    sheet_list->put(js::PropertyKey::symbol(interpreter.atoms().symbol_iterator), array_values, js::builtin_attributes);

    js::Object* css_rule_list = define_interface(in, "CSSRuleList", nullptr);
    define_getter(in, *css_rule_list, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        auto* list = this_value.is_object() ? dynamic_cast<RuleListObject*>(this_value.as_object()) : nullptr;
        if (!list)
            return interp.throw_type_error("Illegal invocation");
        std::vector<RulePtr> const* rules = list->rules();
        return js::Value::number(rules ? static_cast<double>(rules->size()) : 0);
    });
    define_operation(interpreter, *css_rule_list, "item", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        auto* list = this_value.is_object() ? dynamic_cast<RuleListObject*>(this_value.as_object()) : nullptr;
        if (!list)
            return interp.throw_type_error("Illegal invocation");
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        std::vector<RulePtr> const* rules = list->rules();
        if (!rules || std::isnan(*index) || *index < 0 || *index >= static_cast<double>(rules->size()))
            return js::Value::null();
        return js::Value::object(rule_object(internals_of(interp), list->rule ? list->rule->sheet : list->sheet, (*rules)[static_cast<std::size_t>(*index)]));
    });
    css_rule_list->put(js::PropertyKey::symbol(interpreter.atoms().symbol_iterator), array_values, js::builtin_attributes);

    // MediaList (CSSOM §4.1).
    js::Object* media = define_interface(in, "MediaList", nullptr);
    define_getter(
        in, *media, "mediaText",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<MediaListObject*> const list = this_media(interp, this_value);
            if (!list)
                return std::nullopt;
            return internals_of(interp).string(media_text(**list));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<MediaListObject*> const list = this_media(interp, this_value);
            if (!list)
                return std::nullopt;
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> text = js::argument(args, 0).is_null() ? std::optional<std::string>("") : internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            set_media_text(internals, **list, std::move(*text));
            return js::Value::undefined();
        });
    define_getter(in, *media, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaListObject*> const list = this_media(interp, this_value);
        if (!list)
            return std::nullopt;
        return js::Value::number(static_cast<double>(media_items(media_text(**list)).size()));
    });
    define_operation(interpreter, *media, "item", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<MediaListObject*> const list = this_media(interp, this_value);
        if (!list)
            return std::nullopt;
        std::optional<double> const index = interp.to_number(js::argument(args, 0));
        if (!index)
            return std::nullopt;
        std::vector<std::string> const items = media_items(media_text(**list));
        if (std::isnan(*index) || *index < 0 || *index >= static_cast<double>(items.size()))
            return js::Value::null();
        return internals_of(interp).string(items[static_cast<std::size_t>(*index)]);
    });
    define_operation(interpreter, *media, "toString", 0, [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<MediaListObject*> const list = this_media(interp, this_value);
        if (!list)
            return std::nullopt;
        return internals_of(interp).string(media_text(**list));
    });
    define_operation(interpreter, *media, "appendMedium", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<MediaListObject*> const list = this_media(interp, this_value);
        if (!list)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const medium = internals.to_utf8(js::argument(args, 0));
        if (!medium)
            return std::nullopt;
        std::vector<std::string> items = media_items(media_text(**list));
        if (std::find(items.begin(), items.end(), *medium) == items.end()) {
            items.push_back(*medium);
            std::string text;
            for (std::string const& item : items)
                text += (text.empty() ? "" : ", ") + item;
            set_media_text(internals, **list, std::move(text));
        }
        return js::Value::undefined();
    });
    define_operation(interpreter, *media, "deleteMedium", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<MediaListObject*> const list = this_media(interp, this_value);
        if (!list)
            return std::nullopt;
        Realm::Internals& internals = internals_of(interp);
        std::optional<std::string> const medium = internals.to_utf8(js::argument(args, 0));
        if (!medium)
            return std::nullopt;
        std::vector<std::string> items = media_items(media_text(**list));
        auto const found = std::find(items.begin(), items.end(), *medium);
        if (found == items.end())
            return internals.throw_dom_exception("NotFoundError", "Failed to execute 'deleteMedium' on 'MediaList': Failed to delete '" + *medium + "'.");
        items.erase(found);
        std::string text;
        for (std::string const& item : items)
            text += (text.empty() ? "" : ", ") + item;
        set_media_text(internals, **list, std::move(text));
        return js::Value::undefined();
    });

    // CSSRule (CSSOM §6.4) and its kinds.
    js::Object* css_rule = define_interface(in, "CSSRule", nullptr);
    struct Constant {
        std::string_view name;
        int value;
    };
    static constexpr Constant constants[] = {
        { "STYLE_RULE", 1 },
        { "CHARSET_RULE", 2 },
        { "IMPORT_RULE", 3 },
        { "MEDIA_RULE", 4 },
        { "FONT_FACE_RULE", 5 },
        { "PAGE_RULE", 6 },
        { "KEYFRAMES_RULE", 7 },
        { "KEYFRAME_RULE", 8 },
        { "MARGIN_RULE", 9 },
        { "NAMESPACE_RULE", 10 },
        { "COUNTER_STYLE_RULE", 11 },
        { "SUPPORTS_RULE", 12 },
        { "FONT_FEATURE_VALUES_RULE", 14 },
    };
    if (std::optional<js::Value> const constructor = css_rule->get(interpreter, interpreter.key("constructor"), js::Value::object(css_rule));
        constructor && constructor->is_object()) {
        for (Constant const& constant : constants) {
            // (Web IDL §3.7.2: a constant is enumerable, and nothing else.)
            constructor->as_object()->put(interpreter.key(constant.name), js::Value::number(constant.value), js::Enumerable);
            css_rule->put(interpreter.key(constant.name), js::Value::number(constant.value), js::Enumerable);
        }
    }
    define_getter(
        in, *css_rule, "cssText",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<RuleObject*> const rule = this_rule(interp, this_value);
            if (!rule)
                return std::nullopt;
            return internals_of(interp).string(rule_text(*(*rule)->rule));
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            // Setting it does nothing (CSSOM §6.4.1).
            if (!this_rule(interp, this_value))
                return std::nullopt;
            return js::Value::undefined();
        });
    define_getter(in, *css_rule, "type", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        return js::Value::number(legacy_type((*rule)->rule->kind));
    });
    define_getter(in, *css_rule, "parentRule", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        CssomRule* const parent = (*rule)->rule->parent;
        if (!parent || !(*rule)->sheet)
            return js::Value::null();
        // The parent's object: the rule is reached through it.
        for (auto const& [held, object] : (*rule)->sheet->rule_objects) {
            if (held == parent)
                return js::Value::object(object);
        }
        return js::Value::null();
    });
    define_getter(in, *css_rule, "parentStyleSheet", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        return (*rule)->sheet ? js::Value::object((*rule)->sheet) : js::Value::null();
    });

    // The rule kinds that hold rules: cssRules, insertRule, deleteRule.
    auto const grouping = [&](js::Object& prototype) {
        define_getter(in, prototype, "cssRules", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<RuleObject*> const rule = this_rule(interp, this_value);
            if (!rule)
                return std::nullopt;
            return js::Value::object(rule_list(internals_of(interp), (*rule)->sheet, *rule));
        });
        define_operation(interpreter, prototype, "insertRule", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<RuleObject*> const rule = this_rule(interp, this_value);
            if (!rule)
                return std::nullopt;
            Realm::Internals& internals = internals_of(interp);
            std::optional<std::string> const text = internals.to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            std::optional<double> index = 0.0;
            if (args.size() > 1)
                index = interp.to_number(args[1]);
            if (!index)
                return std::nullopt;
            CssomRule& held = *(*rule)->rule;
            std::optional<std::uint32_t> const at = insert_rule(internals, held.rules, &held, *text,
                std::isnan(*index) ? 0.0 : std::trunc(*index), false);
            if (!at)
                return std::nullopt;
            changed(**rule);
            return js::Value::number(*at);
        });
        define_operation(interpreter, prototype, "deleteRule", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<RuleObject*> const rule = this_rule(interp, this_value);
            if (!rule)
                return std::nullopt;
            std::optional<double> const index = interp.to_number(js::argument(args, 0));
            if (!index)
                return std::nullopt;
            if (!delete_rule(internals_of(interp), (*rule)->rule->rules, (*rule)->sheet, std::isnan(*index) ? 0.0 : std::trunc(*index)))
                return std::nullopt;
            changed(**rule);
            return js::Value::undefined();
        });
    };
    // The rule kinds that hold declarations: style.
    auto const declared = [&](js::Object& prototype) {
        define_getter(
            in, prototype, "style",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<RuleObject*> const rule = this_rule(interp, this_value);
                if (!rule)
                    return std::nullopt;
                if (!(*rule)->style) {
                    auto store = std::make_shared<RuleDeclarations>((*rule)->rule, *rule);
                    js::Value const style = make_rule_style_declaration(internals_of(interp), std::move(store), *rule, (*rule)->rule->kind == RuleKind::PositionTry);
                    (*rule)->style = style.as_object();
                }
                return js::Value::object((*rule)->style);
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                // [PutForwards=cssText]
                std::optional<RuleObject*> const rule = this_rule(interp, this_value);
                if (!rule)
                    return std::nullopt;
                std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
                if (!text)
                    return std::nullopt;
                (*rule)->rule->declarations = css::parse_declaration_list(*text);
                changed(**rule);
                return js::Value::undefined();
            });
    };
    // A text attribute of a rule's prelude, read-only or written back.
    auto const prelude_text = [&](js::Object& prototype, std::string_view name, bool writable) {
        js::NativeFunction::Callback setter;
        if (writable) {
            setter = [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<RuleObject*> const rule = this_rule(interp, this_value);
                if (!rule)
                    return std::nullopt;
                std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
                if (!text)
                    return std::nullopt;
                CssomRule& held = *(*rule)->rule;
                std::vector<css::ComponentValue> const values = css::parse_component_value_list(*text);
                if (held.kind == RuleKind::Style) {
                    // A selector that does not parse leaves the rule as it was.
                    std::optional<std::string> prelude = style_prelude(values, around_of(held.parent));
                    if (!prelude)
                        return js::Value::undefined();
                    held.prelude = std::move(*prelude);
                    changed(**rule);
                    return js::Value::undefined();
                }
                held.prelude = tidy(values);
                changed(**rule);
                return js::Value::undefined();
            };
        }
        define_getter(
            in, prototype, name,
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<RuleObject*> const rule = this_rule(interp, this_value);
                if (!rule)
                    return std::nullopt;
                return internals_of(interp).string((*rule)->rule->prelude);
            },
            std::move(setter));
    };

    js::Object* grouping_rule = define_interface(in, "CSSGroupingRule", css_rule);
    grouping(*grouping_rule);
    js::Object* condition_rule = define_interface(in, "CSSConditionRule", grouping_rule);
    prelude_text(*condition_rule, "conditionText", false);

    js::Object* style_rule = define_interface(in, "CSSStyleRule", grouping_rule);
    prelude_text(*style_rule, "selectorText", true);
    declared(*style_rule);

    js::Object* media_rule = define_interface(in, "CSSMediaRule", condition_rule);
    define_getter(in, *media_rule, "media", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        if (!(*rule)->media)
            (*rule)->media = media_list(internals_of(interp), (*rule)->sheet, *rule);
        return js::Value::object((*rule)->media);
    });
    define_getter(in, *media_rule, "matches", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        if (!this_rule(interp, this_value))
            return std::nullopt;
        return js::Value::boolean(true);
    });
    define_interface(in, "CSSSupportsRule", condition_rule);
    js::Object* container_rule = define_interface(in, "CSSContainerRule", condition_rule);
    prelude_text(*container_rule, "containerQuery", false);
    define_getter(in, *container_rule, "containerName", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        std::string const& prelude = (*rule)->rule->prelude;
        std::size_t const end = prelude.find_first_of(" (");
        std::string name = end == 0 ? std::string() : prelude.substr(0, end);
        if (name == "not" || name == "style" || name == "scroll-state")
            name.clear();
        return internals_of(interp).string(name);
    });
    js::Object* layer_block = define_interface(in, "CSSLayerBlockRule", grouping_rule);
    prelude_text(*layer_block, "name", false);
    js::Object* layer_statement = define_interface(in, "CSSLayerStatementRule", css_rule);
    define_getter(in, *layer_statement, "nameList", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        js::Interpreter::Roots const roots(interp);
        js::Object* array = interp.new_array();
        interp.root(js::Value::object(array));
        std::uint32_t index = 0;
        for (std::string const& name : media_items((*rule)->rule->prelude))
            array->put(js::PropertyKey::index(index++), internals_of(interp).string(name));
        // A FrozenArray (css-cascade-5 §8.2).
        if (!js::set_integrity_level(interp, *array, true))
            return std::nullopt;
        return js::Value::object(array);
    });
    js::Object* scope_rule = define_interface(in, "CSSScopeRule", grouping_rule);
    for (std::string_view const end : { "start", "end" }) {
        bool const start = end == "start";
        define_getter(in, *scope_rule, end, [start](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<RuleObject*> const rule = this_rule(interp, this_value);
            if (!rule)
                return std::nullopt;
            // "(.a) to (.b)": the parenthesized selectors on each side of
            // `to`, either of which may be missing.
            bool after_to = false;
            for (css::ComponentValue const& value : css::parse_component_value_list((*rule)->rule->prelude)) {
                if (value.is_token(css::Token::Type::Ident))
                    after_to = true;
                else if (value.is_block() && after_to != start)
                    return internals_of(interp).string(tidy(value.block().values));
            }
            return js::Value::null();
        });
    }
    define_interface(in, "CSSStartingStyleRule", grouping_rule);

    js::Object* import_rule = define_interface(in, "CSSImportRule", css_rule);
    define_getter(in, *import_rule, "href", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        std::vector<css::ComponentValue> const values = css::parse_component_value_list((*rule)->rule->prelude);
        for (css::ComponentValue const& value : values) {
            if (value.is_token(css::Token::Type::String) || value.is_token(css::Token::Type::Url))
                return internals_of(interp).string(value.token().value);
            if (value.is_function() && lowered(value.function().name) == "url") {
                for (css::ComponentValue const& inner : value.function().values) {
                    if (inner.is_token(css::Token::Type::String))
                        return internals_of(interp).string(inner.token().value);
                }
            }
        }
        return internals_of(interp).string("");
    });
    define_getter(in, *import_rule, "media", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        return js::Value::object(media_list(internals_of(interp), nullptr, *rule));
    });
    // css-cascade-5 §8.1: the layer the import names — "" for an anonymous
    // one, null for none — and its support condition, null for none.
    define_getter(in, *import_rule, "layerName", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        std::optional<css::ImportPrelude> const read = import_prelude_of(*(*rule)->rule);
        return read && read->layer ? internals_of(interp).string(*read->layer) : js::Value::null();
    });
    define_getter(in, *import_rule, "supportsText", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        std::optional<css::ImportPrelude> const read = import_prelude_of(*(*rule)->rule);
        return read && read->supports ? internals_of(interp).string(tidy(*read->supports)) : js::Value::null();
    });
    define_getter(in, *import_rule, "styleSheet", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        if (!this_rule(interp, this_value))
            return std::nullopt;
        return js::Value::null();
    });

    js::Object* font_face_rule = define_interface(in, "CSSFontFaceRule", css_rule);
    declared(*font_face_rule);
    js::Object* page_rule = define_interface(in, "CSSPageRule", grouping_rule);
    prelude_text(*page_rule, "selectorText", true);
    declared(*page_rule);
    js::Object* keyframes_rule = define_interface(in, "CSSKeyframesRule", css_rule);
    prelude_text(*keyframes_rule, "name", true);
    grouping(*keyframes_rule);
    define_getter(in, *keyframes_rule, "length", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        return js::Value::number(static_cast<double>((*rule)->rule->rules.size()));
    });
    define_operation(interpreter, *keyframes_rule, "appendRule", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!text)
            return std::nullopt;
        CssomRule& held = *(*rule)->rule;
        css::Stylesheet const parsed = css::parse_stylesheet("@keyframes x { " + *text + " }");
        if (parsed.rules.size() == 1 && parsed.rules[0].is_at_rule()) {
            for (css::Rule const& child : parsed.rules[0].at_rule().child_rules) {
                if (child.is_qualified()) {
                    if (RulePtr read = read_rule(child, &held, Around::Nothing))
                        held.rules.push_back(std::move(read));
                }
            }
        }
        changed(**rule);
        return js::Value::undefined();
    });
    define_operation(interpreter, *keyframes_rule, "findRule", 1, [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        std::optional<std::string> const key = internals_of(interp).to_utf8(js::argument(args, 0));
        if (!key)
            return std::nullopt;
        std::vector<RulePtr> const& rules = (*rule)->rule->rules;
        for (auto it = rules.rbegin(); it != rules.rend(); ++it) {
            if ((*it)->prelude == *key)
                return js::Value::object(rule_object(internals_of(interp), (*rule)->sheet, *it));
        }
        return js::Value::null();
    });
    js::Object* keyframe_rule = define_interface(in, "CSSKeyframeRule", css_rule);
    prelude_text(*keyframe_rule, "keyText", true);
    declared(*keyframe_rule);
    js::Object* namespace_rule = define_interface(in, "CSSNamespaceRule", css_rule);
    define_getter(in, *namespace_rule, "namespaceURI", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        for (css::ComponentValue const& value : css::parse_component_value_list((*rule)->rule->prelude)) {
            if (value.is_token(css::Token::Type::String) || value.is_token(css::Token::Type::Url))
                return internals_of(interp).string(value.token().value);
        }
        return internals_of(interp).string("");
    });
    define_getter(in, *namespace_rule, "prefix", [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        for (css::ComponentValue const& value : css::parse_component_value_list((*rule)->rule->prelude)) {
            if (value.is_token(css::Token::Type::Ident))
                return internals_of(interp).string(value.token().value);
            if (!value.is_token(css::Token::Type::Whitespace))
                break;
        }
        return internals_of(interp).string("");
    });
    js::Object* counter_style_rule = define_interface(in, "CSSCounterStyleRule", css_rule);
    // name (css-counter-styles-3 §8): set to a name a rule may have, else
    // left as it was.
    define_getter(
        in, *counter_style_rule, "name",
        [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
            std::optional<RuleObject*> const rule = this_rule(interp, this_value);
            if (!rule)
                return std::nullopt;
            return internals_of(interp).string((*rule)->rule->prelude);
        },
        [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
            std::optional<RuleObject*> const rule = this_rule(interp, this_value);
            if (!rule)
                return std::nullopt;
            std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
            if (!text)
                return std::nullopt;
            std::vector<css::ComponentValue> const values = significant_values(css::parse_component_value_list(*text));
            if (values.size() != 1 || !values[0].is_token(css::Token::Type::Ident)
                || !css::counter_style_name_is_valid(values[0].token().value, true))
                return js::Value::undefined();
            (*rule)->rule->prelude = css::serialize_identifier(css::counter_style_name(values[0].token().value));
            changed(**rule);
            return js::Value::undefined();
        });
    // Each descriptor as the rule has it, the empty string for one it has
    // not; set to a value the descriptor takes and the rule can hold — the
    // system only to the same algorithm, the symbols only to as many as
    // the system needs — else left as it was.
    struct CounterStyleAttribute {
        std::string_view attribute;
        std::string_view descriptor;
    };
    static constexpr CounterStyleAttribute counter_style_attributes[] = {
        { "system", "system" }, { "symbols", "symbols" }, { "additiveSymbols", "additive-symbols" },
        { "negative", "negative" }, { "prefix", "prefix" }, { "suffix", "suffix" }, { "range", "range" },
        { "pad", "pad" }, { "speakAs", "speak-as" }, { "fallback", "fallback" },
    };
    for (CounterStyleAttribute const& entry : counter_style_attributes) {
        std::string_view const descriptor = entry.descriptor;
        define_getter(
            in, *counter_style_rule, entry.attribute,
            [descriptor](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                std::optional<RuleObject*> const rule = this_rule(interp, this_value);
                if (!rule)
                    return std::nullopt;
                for (css::Declaration const& declaration : (*rule)->rule->declarations) {
                    if (declaration.name == descriptor)
                        return internals_of(interp).string(tidy(declaration.value));
                }
                return internals_of(interp).string("");
            },
            [descriptor](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                std::optional<RuleObject*> const rule = this_rule(interp, this_value);
                if (!rule)
                    return std::nullopt;
                std::optional<std::string> const text = internals_of(interp).to_utf8(js::argument(args, 0));
                if (!text)
                    return std::nullopt;
                CssomRule& held = *(*rule)->rule;
                std::vector<css::ComponentValue> const value = css::parse_component_value_list(*text);
                std::optional<std::string> const canonical = counter_style_descriptor(descriptor, value);
                if (!canonical)
                    return js::Value::undefined();
                std::vector<css::ComponentValue> const* system = nullptr;
                for (css::Declaration const& declaration : held.declarations) {
                    if (declaration.name == "system")
                        system = &declaration.value;
                }
                if (descriptor == "system"
                    && !css::counter_style_system_keeps_algorithm(system ? *system : std::vector<css::ComponentValue> {}, value))
                    return js::Value::undefined();
                if ((descriptor == "symbols" || descriptor == "additive-symbols") && !css::counter_style_symbols_fit(system, descriptor, value))
                    return js::Value::undefined();
                std::vector<css::Declaration> next = held.declarations;
                css::Declaration declaration;
                declaration.name = std::string(descriptor);
                declaration.value = css::parse_component_value_list(*canonical);
                next.push_back(std::move(declaration));
                held.declarations = counter_style_descriptors(next);
                changed(**rule);
                return js::Value::undefined();
            });
    }
    js::Object* property_rule = define_interface(in, "CSSPropertyRule", css_rule);
    prelude_text(*property_rule, "name", false);
    // Its descriptors as the rule says them (css-properties-values-api-1 §3.4).
    auto const descriptor = [](CssomRule const& rule, std::string_view name) -> css::Declaration const* {
        for (auto it = rule.declarations.rbegin(); it != rule.declarations.rend(); ++it) {
            if (it->name == name)
                return &*it;
        }
        return nullptr;
    };
    define_getter(in, *property_rule, "syntax", [descriptor](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        css::Declaration const* const given = descriptor(*(*rule)->rule, "syntax");
        for (css::ComponentValue const& value : given ? given->value : std::vector<css::ComponentValue> {}) {
            if (value.is_token(css::Token::Type::String))
                return internals_of(interp).string(value.token().value);
        }
        return internals_of(interp).string("");
    });
    define_getter(in, *property_rule, "inherits", [descriptor](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        css::Declaration const* const given = descriptor(*(*rule)->rule, "inherits");
        return js::Value::boolean(given && tidy(given->value) == "true");
    });
    define_getter(in, *property_rule, "initialValue", [descriptor](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
        std::optional<RuleObject*> const rule = this_rule(interp, this_value);
        if (!rule)
            return std::nullopt;
        css::Declaration const* const given = descriptor(*(*rule)->rule, "initial-value");
        if (!given)
            return js::Value::null();
        return internals_of(interp).string(tidy(given->value));
    });
    js::Object* position_try_rule = define_interface(in, "CSSPositionTryRule", css_rule);
    prelude_text(*position_try_rule, "name", false);
    declared(*position_try_rule);
    js::Object* nested_declarations = define_interface(in, "CSSNestedDeclarations", css_rule);
    declared(*nested_declarations);
    define_interface(in, "CSSFontFeatureValuesRule", css_rule);
    define_interface(in, "CSSFontPaletteValuesRule", css_rule);

    // adoptedStyleSheets (CSSOM §6.1.4): constructed sheets of this
    // document, on the document and on its shadow roots — the same
    // observable array each time; assigning one replaces what it holds.
    auto const adopted = [&](js::Object& prototype) {
        define_getter(
            in, prototype, "adoptedStyleSheets",
            [](js::Interpreter& interp, js::Value const& this_value, Args) -> Native {
                auto* wrapper = this_value.is_object() ? dynamic_cast<NodeWrapper*>(this_value.as_object()) : nullptr;
                if (!wrapper || wrapper->detached())
                    return interp.throw_type_error("Illegal invocation");
                return js::Value::object(&adopted_array(internals_of(interp), *wrapper));
            },
            [](js::Interpreter& interp, js::Value const& this_value, Args args) -> Native {
                Realm::Internals& internals = internals_of(interp);
                auto* wrapper = this_value.is_object() ? dynamic_cast<NodeWrapper*>(this_value.as_object()) : nullptr;
                if (!wrapper || wrapper->detached())
                    return interp.throw_type_error("Illegal invocation");
                js::Value const given = js::argument(args, 0);
                if (!given.is_object())
                    return interp.throw_type_error("Failed to set the 'adoptedStyleSheets' property: The provided value cannot be converted to a sequence.");
                js::Interpreter::Roots const roots(interp);
                interp.root(given);
                std::optional<js::Value> const length_value = interp.get(given, interp.key("length"));
                if (!length_value)
                    return std::nullopt;
                std::optional<double> const length = interp.to_number(*length_value);
                if (!length)
                    return std::nullopt;
                std::vector<js::Value> sheets;
                for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(std::max(0.0, *length)); ++i) {
                    std::optional<js::Value> const item = interp.get(given, js::PropertyKey::index(i));
                    if (!item)
                        return std::nullopt;
                    if (!check_adoptable(internals, *item))
                        return std::nullopt;
                    sheets.push_back(interp.root(*item));
                }
                // What the array holds is replaced; the array is the same.
                js::ProxyObject& array = adopted_array(internals, *wrapper);
                auto& handler = static_cast<AdoptedSheetsHandler&>(*array.handler());
                js::ArrayObject& backing = *handler.backing;
                if (!backing.set(interp, interp.key("length"), js::Value::number(0), js::Value::object(&backing)))
                    return std::nullopt;
                for (std::uint32_t i = 0; i < sheets.size(); ++i)
                    backing.put(js::PropertyKey::index(i), sheets[i]);
                adopted_sheets_changed(internals, handler);
                return js::Value::undefined();
            });
    };
    adopted(*in.prototype("Document"));
    if (js::Object* shadow_root = in.prototype("ShadowRoot"))
        adopted(*shadow_root);
}

}
