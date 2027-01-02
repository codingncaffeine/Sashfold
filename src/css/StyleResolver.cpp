#include "svg/Smil.h"
#include "svg/Svg.h"
#include "css/Alignment.h"
#include "css/AnchorStyle.h"
#include "css/RegisteredProperties.h"
#include "css/ShapeOutside.h"
#include "css/StyleResolver.h"

#include "css/ColorSpaces.h"

#include "core/Ascii.h"
#include "core/Bidi.h"
#include "core/Unicode.h"
#include "css/Animation.h"
#include "css/FontFeatures.h"
#include "css/ContainerQueries.h"
#include "css/Grid.h"
#include "css/Parser.h"
#include "css/Selector.h"
#include "css/Stylesheets.h"
#include "dom/Direction.h"
#include "dom/Dom.h"
#include "dom/Forms.h"
#include "net/Url.h"
#include "text/Face.h"
#include "text/FontManager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <iterator>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sashfold::css {

thread_local double g_has_turned_ms = 0; // the time asking whether :has() answers turned (trace)

namespace {

// SASHFOLD_TRACE_RESTYLE: what each update marked, and why each element it
// computed was asked for, told on stderr once the update is done; and which
// selectors make a set's changes reach widely, as the set is compiled.
bool restyle_traced()
{
    static bool const traced = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_RESTYLE"); return asked && *asked && *asked != '0'; }();
    return traced;
}

// A selector written out roughly, for a trace: its features, pseudo-classes
// and combinators.
std::string sketch(ComplexSelector const& selector);
std::string sketch(CompoundSelector const& compound)
{
    std::string text;
    for (SimpleSelector const& simple : compound.simples) {
        switch (simple.kind) {
        case SimpleSelector::Kind::Universal: text += "*"; break;
        case SimpleSelector::Kind::Type: text += simple.name; break;
        case SimpleSelector::Kind::Class: text += "." + simple.name; break;
        case SimpleSelector::Kind::Id: text += "#" + simple.name; break;
        case SimpleSelector::Kind::Attribute: text += "[" + simple.attribute.name + "]"; break;
        case SimpleSelector::Kind::PseudoClass:
        case SimpleSelector::Kind::PseudoElement:
            text += ":" + simple.name;
            if (simple.argument) {
                text += "(";
                for (std::size_t i = 0; i < simple.argument->selectors.size(); ++i)
                    text += (i ? ", " : "") + sketch(simple.argument->selectors[i]);
                text += ")";
            }
            break;
        }
    }
    return text.empty() ? "*" : text;
}
std::string sketch(ComplexSelector const& selector)
{
    std::string text;
    for (std::size_t i = 0; i < selector.compounds.size(); ++i) {
        if (i > 0) {
            Combinator const combinator = selector.combinators[i - 1];
            text += combinator == Combinator::Child ? " > " : combinator == Combinator::NextSibling ? " + " : combinator == Combinator::SubsequentSibling ? " ~ " : " ";
        }
        text += sketch(selector.compounds[i]);
    }
    return text;
}

// Tells a selector that makes changes reach widely, once for each reason and selector.
void trace_wide_reach(std::string_view why, ComplexSelector const& selector)
{
    if (!restyle_traced())
        return;
    static std::mutex lock;
    static std::unordered_set<std::string> told;
    std::string line = "restyle uses: " + std::string(why) + " by " + sketch(selector);
    std::lock_guard const guard(lock);
    if (told.insert(line).second)
        std::cerr << line + "\n";
}

}
// Styles shared between elements (Resolver::shared_styles): 1 shared, 0 each
// element cascades for itself (SASHFOLD_STYLE_SHARING=0), 2 shared and every
// shared one checked against the element's own cascade
// (SASHFOLD_CHECK_STYLE_SHARING=1).
std::atomic<int> g_style_sharing = [] {
    char const* const check = std::getenv("SASHFOLD_CHECK_STYLE_SHARING");
    if (check && *check && *check != '0')
        return 2;
    char const* const asked = std::getenv("SASHFOLD_STYLE_SHARING");
    return asked && *asked == '0' ? 0 : 1;
}();
std::atomic<std::uint64_t> g_styles_shared = 0; // cascades taken from another element
std::atomic<std::uint64_t> g_styles_kept_to_share = 0; // cascades kept for others to take
std::atomic<std::uint64_t> g_styles_shared_wrongly = 0; // what the check found
// SASHFOLD_CHECK_RESTYLE=1: every incremental update is compared with a
// whole resolution of the same document (Restyler::check_live).
bool const g_check_restyle = [] {
    char const* const asked = std::getenv("SASHFOLD_CHECK_RESTYLE");
    return asked && *asked && *asked != '0';
}();
std::atomic<std::uint64_t> g_restyle_checks = 0; // the updates compared
std::atomic<std::uint64_t> g_restyle_check_differences = 0; // the elements found to differ
// Why a cascade neither took a kept style nor was kept (a census's).
enum class Unshared : std::uint8_t {
    Shared,
    NotAsked,
    Root,
    Language,
    RolledBack,
    ReadsItsPlace,
    MeasuresAFace,
    Count,
};
constexpr std::string_view unshared_names[] = {
    "shared", "not asked", "the root", "a declared language", "a keyword rolling the cascade back",
    "a container length or a counter style of its tree", "a length measured from a face",
};
std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Unshared::Count)> g_styles_unshared {};

void note_refused_value(Declaration const& declaration);

namespace {

GapSink& gap_sink()
{
    static GapSink sink;
    return sink;
}

// declaration_is_supported's own probe of whether apply() recognized a
// property name: its business alone, never the real page's, and never
// shared across threads the way the sink above is — a page's stylesheets
// compile on whatever thread loaded them (the WPT harness runs many at
// once), and swapping the one global sink around a probe would race with
// another thread's real gap reporting. A thread-local override note_gap
// checks first keeps every thread's probe to itself.
thread_local bool* t_unknown_property_probe = nullptr;

void note_gap(std::string_view kind, std::string_view item)
{
    if (t_unknown_property_probe && kind == "css property") {
        *t_unknown_property_probe = true;
        return;
    }
    if (GapSink const& sink = gap_sink())
        sink(kind, item);
}

std::string lowercase_copy(std::string_view text)
{
    std::string out;
    for (char const c : text)
        out += static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    return out;
}

// A selector's component values as text, near enough to read in a report.
void append_selector_text(std::vector<ComponentValue> const& values, std::string& out)
{
    for (ComponentValue const& value : values) {
        if (out.size() > 80)
            return;
        if (value.is_function()) {
            out += value.function().name + "(";
            append_selector_text(value.function().values, out);
            out += ")";
        } else if (value.is_block()) {
            bool const square = value.block().open == Token::Type::OpenSquare;
            out += square ? "[" : "(";
            append_selector_text(value.block().values, out);
            out += square ? "]" : ")";
        } else {
            Token const& token = value.token();
            switch (token.type) {
            case Token::Type::Ident: out += token.value; break;
            case Token::Type::Hash: out += "#" + token.value; break;
            case Token::Type::String: out += "\"" + token.value + "\""; break;
            case Token::Type::Delim: out += token.delim < 128 ? static_cast<char>(token.delim) : '?'; break;
            case Token::Type::Colon: out += ":"; break;
            case Token::Type::Comma: out += ","; break;
            case Token::Type::Whitespace: out += " "; break;
            case Token::Type::Number:
            case Token::Type::Percentage:
            case Token::Type::Dimension: out += "N"; break;
            default: out += "?"; break;
            }
        }
    }
}

// The part of a selector list that keeps it from parsing: the first
// pseudo-class or pseudo-element in it that does not parse on its own with
// the arguments written, then a nesting `&` or a namespace `|`, else
// "(other)" — whose text is reported too ("css selector sample").
std::string unparsed_selector_part(std::vector<ComponentValue> const& prelude)
{
    Token star;
    star.type = Token::Type::Delim;
    star.delim = '*';
    Token colon;
    colon.type = Token::Type::Colon;
    for (std::size_t i = 0; i + 1 < prelude.size(); ++i) {
        if (!prelude[i].is_token(Token::Type::Colon))
            continue;
        std::vector<ComponentValue> probe { ComponentValue { star }, ComponentValue { colon } };
        std::size_t j = i + 1;
        std::string colons = ":";
        if (prelude[j].is_token(Token::Type::Colon)) {
            colons = "::";
            probe.push_back(ComponentValue { colon });
            if (++j >= prelude.size())
                break;
        }
        std::string name;
        if (prelude[j].is_token(Token::Type::Ident))
            name = colons + lowercase_copy(prelude[j].token().value);
        else if (prelude[j].is_function())
            name = colons + lowercase_copy(prelude[j].function().name) + "()";
        else
            continue;
        probe.push_back(prelude[j]);
        if (!parse_selector_list(probe))
            return name;
        i = j;
    }
    for (ComponentValue const& value : prelude) {
        if (value.is_token(Token::Type::Delim) && (value.token().delim == '&' || value.token().delim == '|'))
            return value.token().delim == '&' ? "&" : "|";
    }
    std::string text;
    append_selector_text(prelude, text);
    note_gap("css selector sample", text);
    return "(other)";
}

// The built-in UA stylesheet: the HTML rendering section's defaults for the
// reader web, kept to the first property set.
constexpr std::string_view ua_stylesheet = R"CSS(
html { display: block }
head, style, script, title, meta, link, base, template, noscript, rp { display: none }
slot { display: contents }
body { display: block; margin: 8px }
address, article, aside, blockquote, center, dd, details, dialog, div, dl, dt,
fieldset, figcaption, figure, footer, form, header, hgroup, hr, legend, listing, optgroup, option,
main, menu, nav, ol, p, plaintext, pre, search, section, summary, ul, xmp,
h1, h2, h3, h4, h5, h6, dir { display: block }
[hidden] { display: none }
[inert] { interactivity: inert !important }
details > summary:first-of-type { display: list-item; counter-increment: list-item 0; list-style: inside disclosure-closed }
details[open] > summary:first-of-type { list-style-type: disclosure-open }
details:-sashfold-bare-details::before { display: list-item; counter-increment: list-item 0; list-style: inside disclosure-closed; content: "Details" }
details[open]:-sashfold-bare-details::before { list-style-type: disclosure-open }
table { display: table; border-collapse: separate; border-spacing: 2px; border-color: gray }
caption { display: table-caption }
tbody { display: table-row-group; vertical-align: middle }
thead { display: table-header-group; vertical-align: middle }
tfoot { display: table-footer-group; vertical-align: middle }
tr { display: table-row; vertical-align: inherit }
table > tr { vertical-align: middle }
marker { overflow: hidden }
col { display: table-column }
colgroup { display: table-column-group }
td, th { display: table-cell; vertical-align: inherit; padding: 1px }
th { font-weight: bold }
li { display: list-item }
p, blockquote, figure, dl, ol, ul, pre, listing, plaintext, xmp { margin-block-start: 1em; margin-block-end: 1em }
blockquote, figure { margin-inline-start: 40px; margin-inline-end: 40px }
ol, ul, dir, menu { padding-inline-start: 40px }
ol, ul, dir, menu { counter-reset: list-item }
ol { list-style-type: decimal }
ul ul { list-style-type: circle }
ul ul ul { list-style-type: square }
dd { margin-inline-start: 40px }
h1 { font-size: 2em; margin-block-start: 0.67em; margin-block-end: 0.67em; font-weight: bold }
h2 { font-size: 1.5em; margin-block-start: 0.83em; margin-block-end: 0.83em; font-weight: bold }
h3 { font-size: 1.17em; margin-block-start: 1em; margin-block-end: 1em; font-weight: bold }
h4 { margin-block-start: 1.33em; margin-block-end: 1.33em; font-weight: bold }
h5 { font-size: 0.83em; margin-block-start: 1.67em; margin-block-end: 1.67em; font-weight: bold }
h6 { font-size: 0.67em; margin-block-start: 2.33em; margin-block-end: 2.33em; font-weight: bold }
b, strong { font-weight: bolder }
i, em, cite, dfn, var, address { font-style: italic }
small { font-size: 0.83em }
big { font-size: 1.17em }
sub { vertical-align: sub; font-size: smaller }
sup { vertical-align: super; font-size: smaller }
pre, listing, plaintext, xmp { white-space: pre }
pre, listing, plaintext, xmp, code, kbd, samp, tt { font-family: monospace }
nobr { white-space: nowrap }
ruby { display: ruby }
rb { display: ruby-base }
rt { display: ruby-text }
rtc { display: ruby-text-container }
rp { display: none }
ruby, rb, rt, rtc { unicode-bidi: isolate }
rt, rtc { font-variant-east-asian: ruby; text-emphasis: none; white-space: nowrap; line-height: 1; text-indent: 0 }
rtc, :not(rtc) > rt { font-size: 50% }
rtc:lang(zh-TW), :not(rtc) > rt:lang(zh-TW) { font-size: 30% }
a:link { color: LinkText; text-decoration: underline }
s, strike, del { text-decoration: line-through }
u, ins { text-decoration: underline }
center { text-align: -webkit-center }
caption, th { text-align: center }
hr { color: gray; border-style: inset; border-width: 1px; margin-block: 0.5em; margin-inline: auto; overflow: hidden }
mark { background-color: Mark; color: MarkText }
input, textarea, select, button { font-size: 13.333px; line-height: normal; font-family: sans-serif; letter-spacing: normal; word-spacing: normal; text-transform: none; text-indent: 0; text-shadow: none }
input, textarea, select { text-align: start }
input[type=hidden] { display: none }
input[type=checkbox], input[type=radio] { margin: 3px 3px 3px 4px }
button, select, input[type=button i], input[type=submit i], input[type=reset i], input[type=file i], input[type=checkbox i], input[type=radio i], input[type=search i] { box-sizing: border-box }
input, textarea, select { color: FieldText }
input, textarea, select, progress, meter { appearance: auto }
input[type=range i] { box-sizing: border-box; margin: 2px }
input[type=range i]::-webkit-slider-runnable-track { box-sizing: border-box }
input[type=range i]::-webkit-slider-thumb { box-sizing: border-box; appearance: auto }
input[type=color i] { box-sizing: border-box; inline-size: 50px; block-size: 27px; padding: 1px 2px; border: 1px solid ButtonBorder; background-color: ButtonFace }
input[type=color i]::-webkit-color-swatch-wrapper { box-sizing: border-box; padding: 4px 2px }
input[type=color i]::-webkit-color-swatch { box-sizing: border-box; border: 1px solid #777 }
input[type=file i]::file-selector-button { box-sizing: border-box; appearance: auto; padding: 1px 8px; border: 1px solid ButtonBorder; margin-inline-end: 6px }
input::-webkit-inner-spin-button, input::-webkit-search-cancel-button, input::-webkit-calendar-picker-indicator { appearance: auto }
progress, meter { display: inline-block; box-sizing: border-box; inline-size: 10em; block-size: 1em; vertical-align: -0.2em }
meter { inline-size: 5em }
progress::-webkit-progress-bar { box-sizing: border-box; background-color: gray }
progress::-webkit-progress-value { box-sizing: border-box; background-color: green }
meter::-webkit-meter-bar { box-sizing: border-box; background-color: #e5e5e5 }
meter::-webkit-meter-optimum-value { box-sizing: border-box; background-color: #107c10 }
meter::-webkit-meter-suboptimum-value { box-sizing: border-box; background-color: #ffb900 }
meter::-webkit-meter-even-less-good-value { box-sizing: border-box; background-color: #d83b01 }
button, input[type=button i], input[type=submit i], input[type=reset i] { color: ButtonText; text-align: center }
button { display: inline-block; padding: 1px 6px; border: 2px outset ButtonBorder; background-color: ButtonFace; appearance: auto }
textarea { white-space: pre-wrap }
[dir=ltr i] { direction: ltr }
[dir=rtl i] { direction: rtl }
[dir], bdi, output { unicode-bidi: isolate }
bdo, bdo[dir] { unicode-bidi: isolate-override }
pre[dir=auto i], textarea[dir=auto i] { unicode-bidi: plaintext }
iframe { border: 2px inset }
video { object-fit: contain }
audio, canvas, embed, iframe, img, object, video, input[type=image i] { overflow: clip; overflow-clip-margin: content-box }
svg:not(:root) { overflow: hidden; overflow-clip-margin: content-box }
frameset, frame { display: block }
noframes { display: none }
dialog { position: absolute; inset-inline-start: 0; inset-inline-end: 0; width: fit-content; height: fit-content;
  margin: auto; border: solid; padding: 1em; color: CanvasText; background-color: Canvas }
dialog:not([open]) { display: none }
dialog:modal { position: fixed; overflow: auto; inset-block: 0; max-width: calc(100% - 6px - 2em);
  max-height: calc(100% - 6px - 2em); visibility: visible }
::backdrop { display: block; position: fixed; inset: 0 }
dialog:modal::backdrop { background-color: rgba(0, 0, 0, 0.1) }
[popover]:popover-open::backdrop { pointer-events: none !important; background-color: transparent }
[popover]:not(:popover-open):not(dialog[open]) { display: none }
dialog:popover-open { display: block }
[popover] { position: fixed; inset: 0; width: fit-content; height: fit-content; margin: auto; border: solid;
  padding: 0.25em; overflow: auto; color: CanvasText; background-color: Canvas }
datalist { display: none }
audio:not([controls]) { display: none !important }
:focus-visible { outline: auto 1px }
)CSS";

enum class CascadeRank : int {
    UserAgentNormal = 1,
    UserNormal = 2,
    AuthorNormal = 3,
    StyleAttributeNormal = 4,
    AuthorImportant = 5,
    StyleAttributeImportant = 6,
    UserImportant = 7,
    UserAgentImportant = 8,
    // css-cascade-5 §6.1: what animations set, above every normal
    // declaration and below the important ones; and what transitions set,
    // above everything.
    Animation = 9,
    Transition = 10,
    // css-anchor-position-1 §6.4: the @position-try rule a box is in, above
    // the author's normal declarations and below the animations.
    PositionTry = 11,
};

// A sheet read once: its rules as parsed, and each qualified rule's
// selectors parsed beside it (nothing for a prelude that is no selector
// list). Reading a sheet is the dear part of compiling it, and the same
// sheets are compiled again and again — the built-in one for every page and
// every frame's document, a page's own whenever its window crosses one of
// their breakpoints — so what was read is kept, by the sheet's text, for
// the sixty-four sheets used last. The kept list is one for the process
// and every document's thread reads and reorders it, so it is held under
// a lock; what it hands out is immutable, so a prepared sheet is shared
// freely once taken.
struct PreparedSheet {
    std::shared_ptr<Stylesheet const> sheet; // the parser's kept parse, shared with every other reader
    std::unordered_map<QualifiedRule const*, std::optional<SelectorList>> selectors;
    // css-nesting-1 §3.2: a run of declarations among a style rule's nested
    // rules (or inside an at-rule nested in one) applies to what that rule
    // matches — its list, kept here. Absent for a run with no style rule
    // around it, or under one whose selector was invalid.
    std::unordered_map<NestedDeclarations const*, SelectorList const*> nested_parents;
    // css-cascade-6 §3.5.2: each @scope block's boundaries; a block whose
    // prelude is invalid is not here, and nothing in it was read.
    std::unordered_map<AtRule const*, ScopeBoundaries> scopes;
};

// `parent` is the nearest style rule's selector list around these rules;
// `nested` says there is one at all, even an invalid one, whose rules then
// all go with it. `scoped` says the rules are an @scope block's own, with
// no style rule between: their selectors are relative to the scoping root,
// and `parent` is the list that stands for it.
void prepare_rules(std::vector<Rule> const& rules, PreparedSheet& prepared, SelectorList const* parent = nullptr,
    bool nested = false, bool scoped = false)
{
    for (Rule const& rule : rules) {
        if (rule.is_at_rule()) {
            AtRule const& at = std::get<AtRule>(rule.value);
            if (ascii_ci_equals(at.name, "scope")) {
                // `&` in <scope-start> is the style rule around, if one is.
                if (!at.has_block || (nested && !scoped && !parent))
                    continue;
                std::optional<ScopeBoundaries> boundaries
                    = parse_scope_boundaries(at.prelude, nested && !scoped ? parent : nullptr, scoped);
                if (!boundaries)
                    continue;
                prepared.scopes.emplace(&at, std::move(*boundaries));
                prepare_rules(at.child_rules, prepared, &scoping_root_selector_list(), true, true);
                continue;
            }
            prepare_rules(at.child_rules, prepared, parent, nested, scoped);
        } else if (rule.is_qualified()) {
            QualifiedRule const& qualified = std::get<QualifiedRule>(rule.value);
            std::optional<SelectorList> list;
            if (scoped)
                list = parse_scoped_selector_list(qualified.prelude);
            else if (!nested)
                list = parse_selector_list(qualified.prelude);
            else if (parent)
                list = parse_nested_selector_list(qualified.prelude, *parent);
            auto const [kept, added] = prepared.selectors.emplace(&qualified, std::move(list));
            if (!qualified.child_rules.empty())
                prepare_rules(qualified.child_rules, prepared, kept->second ? &*kept->second : nullptr, true);
        } else if (rule.is_nested_declarations() && parent) {
            prepared.nested_parents.emplace(&rule.nested_declarations(), parent);
        }
    }
}

std::shared_ptr<PreparedSheet const> prepared_sheet(std::string_view text)
{
    struct Kept {
        std::string text;
        std::shared_ptr<PreparedSheet const> sheet;
    };
    static std::vector<Kept> kept; // the most recently used first
    static std::mutex kept_mutex;
    constexpr std::size_t most = 64;
    std::lock_guard<std::mutex> const lock(kept_mutex);
    for (std::size_t i = 0; i < kept.size(); ++i) {
        if (kept[i].text.size() == text.size() && kept[i].text == text) {
            std::rotate(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(i), kept.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            return kept.front().sheet;
        }
    }
    auto prepared = std::make_shared<PreparedSheet>();
    prepared->sheet = parse_stylesheet_shared(text);
    prepare_rules(prepared->sheet->rules, *prepared);
    kept.insert(kept.begin(), Kept { std::string(text), prepared });
    if (kept.size() > most)
        kept.pop_back();
    return prepared;
}

// An @container block's conditions — any one true is enough — and the
// block it is inside.
struct ContainerRules {
    std::vector<ContainerCondition> conditions;
    std::shared_ptr<ContainerRules const> outer;
};

// An @scope block around a rule (css-cascade-6 §3.5): where its scopes
// start and where they stop, both in a prepared sheet the rule set keeps,
// and the @scope block around it.
struct ScopeRule {
    // Null for a block that names no start: its one scope starts at the
    // parent of the element that owns the sheet (§3.5.4).
    SelectorList const* start = nullptr;
    SelectorList const* end = nullptr;
    std::shared_ptr<ScopeRule const> outer;
    std::uint32_t sheet = 0; // which of its set's sheets the block is in, for that owner
};

struct CompiledRule {
    // In a prepared sheet, which the rule set keeps for as long as it lives.
    SelectorList const* selectors = nullptr;
    std::vector<Declaration> const* declarations = nullptr;
    // The selector as it was written; none for a run of declarations nested
    // in another rule.
    std::vector<ComponentValue> const* prelude = nullptr;
    bool user_agent = false;
    bool user = false; // of the user origin
    int order = 0; // rule order across all sheets
    // css-cascade-5 §6.4: the cascade layer's place among the layers, the
    // later the stronger for normal declarations; the rules in no layer
    // come last of all. While the sheets are compiled, the layer's node.
    int layer = 0;
    std::shared_ptr<net::Url const> base; // the sheet's URL: what its url() values resolve against
    // The @container blocks the rule is inside, innermost first: it applies
    // to an element only when each block's condition is true for it.
    std::shared_ptr<ContainerRules const> containers;
    // The @scope block the rule is directly inside, if any: it applies to
    // the elements in that block's scopes.
    std::shared_ptr<ScopeRule const> scope;
    // In an @starting-style block (css-transitions-2 §3.3): it applies to
    // what a box that had no style before starts its transitions from.
    bool starting = false;
};

// css-cascade-6 §3.1, scope proximity: a declaration of no scope is as far
// as can be.
constexpr int unscoped = std::numeric_limits<int>::max();

struct MatchedDeclaration {
    Declaration const* declaration = nullptr;
    net::Url const* base = nullptr; // for the URLs in the declaration
    int rank = 0;
    // css-cascade-5 §6.1, "context": which tree's sheet the declaration is
    // from, as the element sees it — 0 its own tree's (and its style
    // attribute), above 0 a tree outside it (::part()), below 0 a shadow
    // tree inside it (::slotted(), then :host). For normal declarations
    // the outer tree wins, for important ones the inner.
    int context = 0;
    int layer = 0;
    Specificity specificity;
    // The steps from the element up to the scoping root its rule matched
    // in: the fewer the stronger, after specificity.
    int proximity = unscoped;
    int order = 0;
    // An animation's or a transition's value for the property `declaration`
    // names, which the cascade writes or copies rather than parses.
    AnimatedProperty const* animated = nullptr;
    // The style rule the declaration is in (a style attribute is one rule,
    // the presentational hints another), and the declaration's place among
    // all the box's declarations once they are sorted: what the keywords
    // that roll the cascade back go by.
    void const* rule = nullptr;
    std::uint32_t place = 0;
    // It is one of a sheet the rule set keeps, and so lives as long as the
    // set does (a style attribute's and a hint's do not).
    bool of_sheet = false;
};

// The ranks whose declarations are important: for those the cascade
// layers count the other way round (css-cascade-5 §6.4).
bool important_rank(int rank)
{
    return rank == static_cast<int>(CascadeRank::AuthorImportant)
        || rank == static_cast<int>(CascadeRank::StyleAttributeImportant)
        || rank == static_cast<int>(CascadeRank::UserImportant)
        || rank == static_cast<int>(CascadeRank::UserAgentImportant);
}

// --- The ancestor filter -------------------------------------------------------

// A counting Bloom filter over the identifiers (#id, .class, tag, each by
// dom::folded_name_hash) of the elements on the way down the tree. A
// selector whose ancestor compounds require an identifier the filter has
// never seen cannot match, and is dropped before the real matcher walks the
// ancestors — the win is that ".site .nav a" costs three counter reads for
// the links it does not fit.
class AncestorFilter {
public:
    void push(std::uint32_t hash)
    {
        std::uint8_t& first = m_counts[hash & mask];
        std::uint8_t& second = m_counts[(hash >> 14) & mask];
        if (first != 255)
            ++first;
        if (second != 255)
            ++second;
    }

    void pop(std::uint32_t hash)
    {
        std::uint8_t& first = m_counts[hash & mask];
        std::uint8_t& second = m_counts[(hash >> 14) & mask];
        if (first != 255 && first != 0)
            --first;
        if (second != 255 && second != 0)
            --second;
    }

    bool may_contain(std::uint32_t hash) const
    {
        return m_counts[hash & mask] != 0 && m_counts[(hash >> 14) & mask] != 0;
    }

    bool may_contain_all(std::vector<std::uint32_t> const& hashes) const
    {
        for (std::uint32_t const hash : hashes) {
            if (!may_contain(hash))
                return false;
        }
        return true;
    }

private:
    static constexpr std::uint32_t mask = (1u << 14) - 1;
    std::array<std::uint8_t, 1u << 14> m_counts {};
};

// Origin and importance, the cascade's first criterion: the built-in
// sheet's normal declarations, the user's, the author's, the animations',
// the author's important ones, the user's, the built-in sheet's, the
// transitions'. A
// style attribute is the author's.
int origin_class(int rank)
{
    switch (static_cast<CascadeRank>(rank)) {
    case CascadeRank::UserAgentNormal:
        return 0;
    case CascadeRank::UserNormal:
        return 1;
    case CascadeRank::AuthorNormal:
    case CascadeRank::StyleAttributeNormal:
        return 2;
    case CascadeRank::PositionTry:
        return 3;
    case CascadeRank::Animation:
        return 4;
    case CascadeRank::AuthorImportant:
    case CascadeRank::StyleAttributeImportant:
        return 5;
    case CascadeRank::UserImportant:
        return 6;
    case CascadeRank::UserAgentImportant:
        return 7;
    case CascadeRank::Transition:
        return 8;
    }
    return 0;
}

// Whether a selector list reads anything inside the element it tests, so
// that a change in there can turn its answer: :has(), :dir() (taken from the
// element's own text under dir=auto) and :empty, at any depth.
bool reads_inside(SelectorList const& list)
{
    for (ComplexSelector const& selector : list.selectors) {
        for (CompoundSelector const& compound : selector.compounds) {
            for (SimpleSelector const& simple : compound.simples) {
                if (simple.pseudo == SimpleSelector::PseudoKind::Has || simple.pseudo == SimpleSelector::PseudoKind::Dir
                    || simple.pseudo == SimpleSelector::PseudoKind::Empty)
                    return true;
                if (simple.argument && reads_inside(*simple.argument))
                    return true;
            }
        }
    }
    return false;
}

bool cascades_before(MatchedDeclaration const& a, MatchedDeclaration const& b)
{
    // Origin and importance, then the tree context, then the rest
    // (css-cascade-5 §6.1).
    if (int const origin_a = origin_class(a.rank), origin_b = origin_class(b.rank); origin_a != origin_b)
        return origin_a < origin_b;
    if (a.context != b.context)
        return important_rank(a.rank) ? a.context > b.context : a.context < b.context;
    if (a.rank != b.rank)
        return a.rank < b.rank;
    if (a.layer != b.layer)
        return important_rank(a.rank) ? a.layer > b.layer : a.layer < b.layer;
    if (a.specificity != b.specificity)
        return a.specificity < b.specificity;
    if (a.proximity != b.proximity)
        return a.proximity > b.proximity;
    return a.order < b.order;
}

// --- Presentational hints -----------------------------------------------------

// HTML's rules for parsing dimension values: digits, an optional fraction,
// an optional percent sign; anything else is not a dimension.
std::string legacy_dimension(std::string_view value)
{
    std::size_t i = 0;
    while (i < value.size() && (value[i] == ' ' || value[i] == '\t' || value[i] == '\n' || value[i] == '\r'))
        ++i;
    std::size_t const start = i;
    while (i < value.size() && value[i] >= '0' && value[i] <= '9')
        ++i;
    if (i == start)
        return {};
    std::string number(value.substr(start, i - start));
    if (i < value.size() && value[i] == '.') {
        std::size_t const dot = i++;
        while (i < value.size() && value[i] >= '0' && value[i] <= '9')
            ++i;
        if (i > dot + 1)
            number += value.substr(dot, i - dot);
    }
    bool const percent = i < value.size() && value[i] == '%';
    return number + (percent ? "%" : "px");
}

// A legacy color: a name or a #-color as CSS has it, or six (or three)
// hex digits without the sign, which HTML allows.
std::string legacy_color(std::string_view value)
{
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\n'))
        value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\n'))
        value.remove_suffix(1);
    if (value.empty())
        return {};
    if (value.front() == '#')
        return std::string(value);
    bool hex = true;
    bool alpha = true;
    for (char const c : value) {
        bool const digit = c >= '0' && c <= '9';
        bool const hex_letter = (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        bool const letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        hex = hex && (digit || hex_letter);
        alpha = alpha && letter;
    }
    if (hex && (value.size() == 3 || value.size() == 6))
        return "#" + std::string(value);
    if (alpha)
        return std::string(value);
    return {};
}

// The style's rarely written SVG properties, for writing: its own copy of
// them, made from the ones it shares when it has not one yet.
template<typename Edit>
void edit_svg_geometry(ComputedStyle& style, Edit const& edit)
{
    SvgGeometry geometry = style.svg_geometry();
    edit(geometry);
    style.svg = geometry == SvgGeometry {} ? nullptr : std::make_shared<SvgGeometry const>(std::move(geometry));
}

// The HTML rendering section's mappings of attributes to properties, as
// declarations: sizes and colors of tables, cells, images and rules; the
// alignment attributes; a table's cellspacing, cellpadding and border,
// the last two reaching its cells.
// SVG's presentation attributes (SVG 2 §15.2): each is the property of
// the same name, as an author declaration of the lowest precedence, so a
// stylesheet rule wins over it. The value goes in as written; a value the
// property's grammar rejects is dropped there, as any declaration is.
bool is_svg_presentation_attribute(dom::Element const& element, std::string_view name)
{
    if (element.namespace_uri() != dom::ns::svg)
        return false;
    static constexpr std::string_view names[] = { "alignment-baseline", "baseline-shift", "clip-path", "clip-rule", "color",
        "color-interpolation", "color-interpolation-filters", "cursor", "direction", "display", "dominant-baseline", "fill",
        "fill-opacity", "fill-rule", "filter", "flood-color", "flood-opacity", "font-family", "font-size", "font-size-adjust",
        "font-stretch", "font-style", "font-variant", "font-weight", "image-rendering", "letter-spacing", "lighting-color",
        "marker-end", "marker-mid", "marker-start", "mask", "mask-type", "opacity", "overflow", "paint-order", "pointer-events",
        "shape-rendering", "stop-color", "stop-opacity", "stroke", "stroke-dasharray", "stroke-dashoffset", "stroke-linecap",
        "stroke-linejoin", "stroke-miterlimit", "stroke-opacity", "stroke-width", "text-anchor", "text-decoration",
        "text-overflow", "text-rendering", "transform-box", "transform-origin", "unicode-bidi", "vector-effect", "visibility",
        "white-space", "word-spacing", "writing-mode" };
    if (std::find(std::begin(names), std::end(names), name) != std::end(names))
        return true;
    // The geometry properties are presentation attributes of the elements
    // they shape and of no other (SVG 2 §7.1).
    std::string const& tag = element.local_name();
    if (name == "cx" || name == "cy")
        return tag == "circle" || tag == "ellipse";
    if (name == "r")
        return tag == "circle";
    if (name == "rx" || name == "ry")
        return tag == "ellipse" || tag == "rect";
    if (name == "x" || name == "y" || name == "width" || name == "height")
        return tag == "svg" || tag == "rect" || tag == "image" || tag == "foreignObject";
    if (name == "d")
        return tag == "path";
    return false;
}

std::optional<std::string> svg_presentation_declaration(std::string_view name, std::string_view value)
{
    // A stray brace or semicolon would end the declaration early and
    // start another: neither belongs in any of these values.
    if (value.empty() || value.find_first_of(";{}") != std::string_view::npos)
        return std::nullopt;
    if (name == "d") {
        // Path data is the string of the property's path(); an error in
        // the attribute keeps the segments before it (SVG 2 §9.5.4),
        // where the property would take nothing.
        return "path(\"" + svg::path_segments_text(svg::path_segments(value)) + "\")";
    }
    // A number with no unit is a length in user units where an attribute
    // gives a length (SVG 2 §4.2.1), which a declaration never allows.
    static constexpr std::string_view lengths[] = { "cx", "cy", "r", "rx", "ry", "x", "y", "width", "height", "font-size",
        "letter-spacing", "word-spacing", "baseline-shift" };
    auto const is_number = [](std::string_view text) {
        auto const space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
        while (!text.empty() && space(text.front()))
            text.remove_prefix(1);
        while (!text.empty() && space(text.back()))
            text.remove_suffix(1);
        std::size_t i = 0;
        if (i < text.size() && (text[i] == '+' || text[i] == '-'))
            ++i;
        std::size_t digits = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9')
            ++i, ++digits;
        if (i < text.size() && text[i] == '.') {
            ++i;
            while (i < text.size() && text[i] >= '0' && text[i] <= '9')
                ++i, ++digits;
        }
        if (digits == 0)
            return false;
        if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
            std::size_t j = i + 1;
            if (j < text.size() && (text[j] == '+' || text[j] == '-'))
                ++j;
            std::size_t exponent = 0;
            while (j < text.size() && text[j] >= '0' && text[j] <= '9')
                ++j, ++exponent;
            if (exponent > 0)
                i = j;
        }
        return i == text.size();
    };
    std::string css(value);
    if (std::find(std::begin(lengths), std::end(lengths), name) != std::end(lengths) && is_number(value))
        css += "px";
    return css;
}

std::string svg_presentational_hints(dom::Element const& element)
{
    std::string css;
    for (dom::Attr const& attribute : element.attributes()) {
        if (!attribute.prefix.empty() || !attribute.namespace_uri.empty() || attribute.value.empty())
            continue;
        if (!is_svg_presentation_attribute(element, attribute.local_name))
            continue;
        std::optional<std::string> const value = svg_presentation_declaration(attribute.local_name, attribute.value);
        if (!value)
            continue;
        css += attribute.local_name;
        css += ':';
        css += *value;
        css += ';';
    }
    return css;
}

std::string presentational_hints(dom::Element const& element)
{
    if (element.namespace_uri() == dom::ns::svg)
        return svg_presentational_hints(element);
    if (!element.is_html())
        return {};
    std::string css;
    auto const attribute = [&](char const* name) -> std::optional<std::string_view> {
        dom::Attr const* const found = element.find_attribute(name);
        if (!found)
            return std::nullopt;
        return std::string_view(found->value);
    };
    auto const add = [&](std::string_view property, std::string const& value) {
        if (value.empty())
            return;
        css += property;
        css += ':';
        css += value;
        css += ';';
    };
    std::string const& tag = element.local_name();
    bool const cell = tag == "td" || tag == "th";
    bool const row = tag == "tr";
    bool const row_group = tag == "tbody" || tag == "thead" || tag == "tfoot";
    bool const column = tag == "col" || tag == "colgroup";
    bool const table = tag == "table";
    bool const heading = tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6';
    // The elements whose width and height attributes map to the dimension
    // properties (HTML §15.4.3): the embedded kinds, and an image button. A
    // canvas's are not among them: they size its bitmap, which is the size
    // the box takes as its own.
    bool const image_button = tag == "input" && attribute("type") && ascii_ci_equals(*attribute("type"), "image");
    bool const embedded = tag == "img" || tag == "iframe" || tag == "video"
        || tag == "embed" || tag == "object" || image_button;

    // dir=auto: the direction is the one its own content reads as. The
    // ltr and rtl values are user-agent rules ([dir=ltr i], [dir=rtl i]);
    // this one cannot be written as a selector, because the answer is in
    // the text. HTML's traversal skips a descendant that states a direction
    // of its own, and the elements whose content is not the element's text.
    // A bdi without a valid direction of its own reads as dir=auto.
    // A telephone number runs left to right unless its field says otherwise.
    if (dom::reads_direction_from_content(element))
        add("direction", dom::directionality(element) == dom::Directionality::Rtl ? "rtl" : "ltr");
    else if (tag == "input" && dom::dir_state(element) == dom::DirState::None && dom::forms::input_type(element) == "tel")
        add("direction", "ltr");
    if (table || cell || column || tag == "hr" || embedded) {
        if (std::optional<std::string_view> const width = attribute("width"))
            add("width", legacy_dimension(*width));
    }
    if (table || cell || row || embedded) {
        if (std::optional<std::string_view> const height = attribute("height"))
            add("height", legacy_dimension(*height));
    }
    // An iframe's frameborder: zero, or a value the rules for parsing
    // integers make nothing of, takes the frame's border away.
    if (tag == "iframe") {
        if (std::optional<std::string_view> const frameborder = attribute("frameborder")) {
            std::string_view text = *frameborder;
            while (!text.empty()
                && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\f'
                    || text.front() == '\r'))
                text.remove_prefix(1);
            if (!text.empty() && (text.front() == '-' || text.front() == '+'))
                text.remove_prefix(1);
            bool nonzero = false;
            for (char const c : text) {
                if (c < '0' || c > '9')
                    break;
                nonzero = nonzero || c != '0';
            }
            if (!nonzero)
                add("border-width", "0");
        }
    }
    // A frameset's or a frame's bordercolor names the color the frameset's
    // borders are drawn in (HTML §15.6): kept on the element's own border
    // color, where the frameset layout reads it back.
    if (tag == "frameset" || tag == "frame") {
        if (std::optional<std::string_view> const color = attribute("bordercolor"))
            add("border-color", legacy_color(*color));
    }
    if (tag == "hr") {
        if (std::optional<std::string_view> const size = attribute("size"))
            add("height", legacy_dimension(*size));
    }
    // The list attributes, through the counter they really mean: `start` puts
    // the counter one below the first item's number, since every item adds
    // one of its own; `value` writes the number this item wears, and the ones
    // after it carry on from there.
    if (tag == "ol" || tag == "li") {
        auto const integer = [](std::string_view text) -> std::optional<long long> {
            std::size_t i = 0;
            while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n'))
                ++i;
            bool const negative = i < text.size() && text[i] == '-';
            if (i < text.size() && (text[i] == '-' || text[i] == '+'))
                ++i;
            if (i >= text.size() || text[i] < '0' || text[i] > '9')
                return std::nullopt;
            long long value = 0;
            for (; i < text.size() && text[i] >= '0' && text[i] <= '9'; ++i) {
                value = value * 10 + (text[i] - '0');
                if (value > 2147483647LL)
                    value = 2147483647LL;
            }
            return negative ? -value : value;
        };
        if (tag == "ol") {
            if (std::optional<std::string_view> const start = attribute("start")) {
                if (std::optional<long long> const n = integer(*start))
                    add("counter-reset", "list-item " + std::to_string(*n - 1));
            }
        } else if (std::optional<std::string_view> const value = attribute("value")) {
            if (std::optional<long long> const n = integer(*value))
                add("counter-set", "list-item " + std::to_string(*n));
        }
    }
    // `type` on a list names the marker's counter style.
    if (tag == "ol" || tag == "ul" || tag == "li") {
        if (std::optional<std::string_view> const type = attribute("type")) {
            std::string_view style;
            if (type->size() == 1) {
                switch (type->front()) {
                case '1': style = "decimal"; break;
                case 'a': style = "lower-alpha"; break;
                case 'A': style = "upper-alpha"; break;
                case 'i': style = "lower-roman"; break;
                case 'I': style = "upper-roman"; break;
                default: break;
                }
            }
            if (style.empty() && (tag == "ul" || tag == "li")) {
                if (ascii_ci_equals(*type, "disc"))
                    style = "disc";
                else if (ascii_ci_equals(*type, "circle"))
                    style = "circle";
                else if (ascii_ci_equals(*type, "square"))
                    style = "square";
            }
            if (!style.empty())
                add("list-style-type", std::string(style));
        }
    }
    if (tag == "body" || table || cell || row || row_group || column || tag == "caption") {
        if (std::optional<std::string_view> const color = attribute("bgcolor"))
            add("background-color", legacy_color(*color));
    }
    if (tag == "body") {
        if (std::optional<std::string_view> const color = attribute("text"))
            add("color", legacy_color(*color));
    }
    if (tag == "font") {
        if (std::optional<std::string_view> const color = attribute("color"))
            add("color", legacy_color(*color));
        if (std::optional<std::string_view> const face = attribute("face"))
            add("font-family", std::string(*face));
        if (std::optional<std::string_view> const size = attribute("size")) {
            // 1..7 on the HTML scale; a sign makes it relative to 3.
            std::string_view text = *size;
            int n = 0;
            bool relative = false;
            int sign = 1;
            if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
                relative = true;
                sign = text.front() == '-' ? -1 : 1;
                text.remove_prefix(1);
            }
            for (char const c : text) {
                if (c < '0' || c > '9')
                    break;
                n = n * 10 + (c - '0');
            }
            if (!text.empty() && text.front() >= '0' && text.front() <= '9') {
                int const level = std::clamp(relative ? 3 + sign * n : n, 1, 7);
                static constexpr char const* sizes[]
                    = { "x-small", "small", "medium", "large", "x-large", "xx-large", "xxx-large" };
                add("font-size", sizes[level - 1]);
            }
        }
    }
    if (std::optional<std::string_view> const align = attribute("align")) {
        std::string_view const value = *align;
        bool const left = ascii_ci_equals(value, "left");
        bool const right = ascii_ci_equals(value, "right");
        bool const center = ascii_ci_equals(value, "center") || ascii_ci_equals(value, "middle");
        if (table) {
            if (center)
                add("margin-left", "auto"), add("margin-right", "auto");
            else if (left)
                add("float", "left");
            else if (right)
                add("float", "right");
        } else if (embedded) {
            if (left)
                add("float", "left");
            else if (right)
                add("float", "right");
        } else if (tag == "hr") {
            if (left)
                add("margin-right", "auto");
            else if (right)
                add("margin-left", "auto");
        } else if (tag == "div" || tag == "p" || heading || cell || row || row_group || column
            || tag == "caption" || tag == "legend" || tag == "figcaption") {
            // A div and the parts of a table align what is inside them as
            // well as their text (HTML §15.3.4, §15.3.8).
            bool const descendants = tag == "div" || cell || row || row_group;
            if (left)
                add("text-align", descendants ? "-webkit-left" : "left");
            else if (right)
                add("text-align", descendants ? "-webkit-right" : "right");
            else if (center)
                add("text-align", descendants ? "-webkit-center" : "center");
            else if (ascii_ci_equals(value, "justify"))
                add("text-align", "justify");
        }
    }
    if (cell || row || row_group || column) {
        if (std::optional<std::string_view> const valign = attribute("valign")) {
            std::string_view const value = *valign;
            if (ascii_ci_equals(value, "top"))
                add("vertical-align", "top");
            else if (ascii_ci_equals(value, "middle") || ascii_ci_equals(value, "center"))
                add("vertical-align", "middle");
            else if (ascii_ci_equals(value, "bottom"))
                add("vertical-align", "bottom");
            else if (ascii_ci_equals(value, "baseline"))
                add("vertical-align", "baseline");
        }
    }
    if (cell && attribute("nowrap"))
        add("white-space", "nowrap");
    if (table) {
        if (std::optional<std::string_view> const spacing = attribute("cellspacing"))
            add("border-spacing", legacy_dimension(*spacing));
        if (std::optional<std::string_view> const border = attribute("border")) {
            std::string const width = legacy_dimension(*border);
            if (width.empty()) {
                add("border-width", "1px"), add("border-style", "outset");
            } else if (width != "0px") {
                add("border-width", width), add("border-style", "outset");
            }
        }
    }
    if (cell) {
        // The enclosing table's cellpadding and border reach the cells.
        for (dom::Node const* parent = element.parent(); parent; parent = parent->parent()) {
            if (!parent->is_element())
                continue;
            auto const& ancestor = static_cast<dom::Element const&>(*parent);
            if (!ancestor.is_html("table"))
                continue;
            if (dom::Attr const* const padding = ancestor.find_attribute("cellpadding"))
                add("padding", legacy_dimension(padding->value));
            if (dom::Attr const* const border = ancestor.find_attribute("border")) {
                std::string const width = legacy_dimension(border->value);
                if (width != "0px")
                    add("border-width", "1px"), add("border-style", "inset");
            }
            break;
        }
    }
    if (tag == "img") {
        if (std::optional<std::string_view> const space = attribute("hspace")) {
            std::string const length = legacy_dimension(*space);
            add("margin-left", length), add("margin-right", length);
        }
        if (std::optional<std::string_view> const space = attribute("vspace")) {
            std::string const length = legacy_dimension(*space);
            add("margin-top", length), add("margin-bottom", length);
        }
        if (std::optional<std::string_view> const border = attribute("border")) {
            std::string const width = legacy_dimension(*border);
            if (!width.empty())
                add("border-width", width), add("border-style", "solid");
        }
    }
    return css;
}

// --- Value parsing ------------------------------------------------------------

// The component values of one declaration with whitespace dropped.
std::vector<ComponentValue const*> significant(std::vector<ComponentValue> const& values)
{
    std::vector<ComponentValue const*> out;
    for (ComponentValue const& value : values) {
        if (!value.is_token(Token::Type::Whitespace))
            out.push_back(&value);
    }
    return out;
}

bool is_ident(ComponentValue const* value, std::string_view name)
{
    return value && value->is_token(Token::Type::Ident)
        && ascii_ci_equals(value->token().value, name);
}

// An integer as the counter properties want it: no unit, no fraction, and
// clamped to what a counter holds.
std::optional<CounterValue> parse_counter_integer(ComponentValue const* value)
{
    if (!value || !value->is_token(Token::Type::Number))
        return std::nullopt;
    if (value->token().numeric_type != Token::NumericType::Integer)
        return std::nullopt; // a fraction is not an integer
    double const number = value->token().numeric_value;
    if (number <= static_cast<double>(counter_value_min))
        return counter_value_min;
    if (number >= static_cast<double>(counter_value_max))
        return counter_value_max;
    return static_cast<CounterValue>(number);
}

// CSS Overflow §3: `visible` and `clip` cannot stand beside an axis that
// scrolls — `visible` becomes `auto` there and `clip` becomes `hidden`,
// both of which clip. The box clips at all when either axis does.
void settle_overflow(ComputedStyle& style)
{
    Overflow const across = style.overflow_x;
    Overflow const down = style.overflow_y;
    if (scrolls(down) && !scrolls(across))
        style.overflow_x = across == Overflow::Clip ? Overflow::Clip : Overflow::Auto;
    if (scrolls(across) && !scrolls(down))
        style.overflow_y = down == Overflow::Clip ? Overflow::Clip : Overflow::Auto;
    style.overflow = style.overflow_x == Overflow::Visible && style.overflow_y == Overflow::Visible
        ? Overflow::Visible
        : Overflow::Hidden;
}

// The names of a font-family value (or a font shorthand's tail):
// comma-separated, each a string or identifiers joined by single spaces.
// Null when any name is bad.
std::shared_ptr<std::vector<std::string>> parse_family_list(
    std::vector<ComponentValue const*> const& values)
{
    auto families = std::make_shared<std::vector<std::string>>();
    std::string current;
    bool after_string = false;
    for (ComponentValue const* value : values) {
        if (value->is_token(Token::Type::Comma)) {
            if (current.empty())
                return nullptr;
            families->push_back(std::move(current));
            current.clear();
            after_string = false;
            continue;
        }
        if (value->is_token(Token::Type::Ident) && !after_string) {
            if (!current.empty())
                current += ' ';
            current += value->token().value;
            continue;
        }
        if (value->is_token(Token::Type::String) && current.empty()) {
            current = value->token().value;
            after_string = true;
            continue;
        }
        return nullptr;
    }
    if (current.empty())
        return nullptr;
    families->push_back(std::move(current));
    return families;
}

bool is_font_size_value(ComponentValue const& value)
{
    if (!value.is_token())
        return false;
    Token const& token = value.token();
    if (token.type == Token::Type::Dimension || token.type == Token::Type::Percentage)
        return true;
    if (token.type == Token::Type::Number)
        return token.numeric_value == 0;
    if (token.type != Token::Type::Ident)
        return false;
    for (std::string_view const keyword : { "xx-small", "x-small", "small", "medium", "large",
             "x-large", "xx-large", "xxx-large", "larger", "smaller" }) {
        if (ascii_ci_equals(token.value, keyword))
            return true;
    }
    return false;
}

// A font shorthand split into its parts: what precedes the size (style,
// variant, weight, normal), the size, a line-height after a slash, and the
// family. nullopt when the value is not one — the system font keywords
// included.
struct FontShorthand {
    std::vector<ComponentValue const*> before;
    ComponentValue const* size = nullptr;
    ComponentValue const* line_height = nullptr;
    std::vector<ComponentValue const*> family;
};

std::optional<FontShorthand> split_font_shorthand(std::vector<ComponentValue const*> const& values)
{
    FontShorthand parts;
    std::size_t i = 0;
    for (; i < values.size() && !is_font_size_value(*values[i]); ++i) {
        if (parts.before.size() >= 4)
            return std::nullopt;
        parts.before.push_back(values[i]);
    }
    if (i >= values.size())
        return std::nullopt;
    parts.size = values[i++];
    if (i < values.size() && values[i]->is_token(Token::Type::Delim)
        && values[i]->token().delim == U'/') {
        ++i;
        if (i >= values.size())
            return std::nullopt;
        parts.line_height = values[i++];
    }
    for (; i < values.size(); ++i)
        parts.family.push_back(values[i]);
    if (parts.family.empty())
        return std::nullopt;
    return parts;
}

// Whether what stands before the size is all of it style, variant, weight or
// width: with one word that is not, the whole shorthand is left out.
bool leads_font_shorthand(FontShorthand const& parts)
{
    for (ComponentValue const* const value : parts.before) {
        bool const known = is_ident(value, "normal") || is_ident(value, "small-caps") || is_ident(value, "italic") || is_ident(value, "oblique")
            || is_ident(value, "bold") || is_ident(value, "bolder") || is_ident(value, "lighter")
            || (value->is_token(Token::Type::Number) && value->token().numeric_value >= 1 && value->token().numeric_value <= 1000)
            || (value->is_token(Token::Type::Ident) && font_stretch_percent_of(*value));
        if (!known)
            return false;
    }
    return true;
}

struct NamedColor {
    std::string_view name;
    Color color;
};

// The named colors we are sure of; a missing name means the declaration is
// ignored (safe), a wrong value would render wrong (not safe), so this list
// only grows with verified entries.
constexpr NamedColor named_colors[] = {
    { "black", Color { 0, 0, 0, 255 } },
    { "silver", Color { 192, 192, 192, 255 } },
    { "gray", Color { 128, 128, 128, 255 } },
    { "grey", Color { 128, 128, 128, 255 } },
    { "white", Color { 255, 255, 255, 255 } },
    { "maroon", Color { 128, 0, 0, 255 } },
    { "red", Color { 255, 0, 0, 255 } },
    { "purple", Color { 128, 0, 128, 255 } },
    { "fuchsia", Color { 255, 0, 255, 255 } },
    { "magenta", Color { 255, 0, 255, 255 } },
    { "green", Color { 0, 128, 0, 255 } },
    { "lime", Color { 0, 255, 0, 255 } },
    { "olive", Color { 128, 128, 0, 255 } },
    { "yellow", Color { 255, 255, 0, 255 } },
    { "navy", Color { 0, 0, 128, 255 } },
    { "blue", Color { 0, 0, 255, 255 } },
    { "teal", Color { 0, 128, 128, 255 } },
    { "aqua", Color { 0, 255, 255, 255 } },
    { "cyan", Color { 0, 255, 255, 255 } },
    { "orange", Color { 255, 165, 0, 255 } },
    { "brown", Color { 165, 42, 42, 255 } },
    { "pink", Color { 255, 192, 203, 255 } },
    { "gold", Color { 255, 215, 0, 255 } },
    { "indigo", Color { 75, 0, 130, 255 } },
    { "violet", Color { 238, 130, 238, 255 } },
    { "crimson", Color { 220, 20, 60, 255 } },
    { "coral", Color { 255, 127, 80, 255 } },
    { "salmon", Color { 250, 128, 114, 255 } },
    { "khaki", Color { 240, 230, 140, 255 } },
    { "beige", Color { 245, 245, 220, 255 } },
    { "ivory", Color { 255, 255, 240, 255 } },
    { "snow", Color { 255, 250, 250, 255 } },
    { "tomato", Color { 255, 99, 71, 255 } },
    { "orchid", Color { 218, 112, 214, 255 } },
    { "plum", Color { 221, 160, 221, 255 } },
    { "tan", Color { 210, 180, 140, 255 } },
    { "wheat", Color { 245, 222, 179, 255 } },
    { "lavender", Color { 230, 230, 250, 255 } },
    { "turquoise", Color { 64, 224, 208, 255 } },
    { "chocolate", Color { 210, 105, 30, 255 } },
    { "skyblue", Color { 135, 206, 235, 255 } },
    { "lightblue", Color { 173, 216, 230, 255 } },
    { "lightgray", Color { 211, 211, 211, 255 } },
    { "lightgrey", Color { 211, 211, 211, 255 } },
    { "lightgreen", Color { 144, 238, 144, 255 } },
    { "lightyellow", Color { 255, 255, 224, 255 } },
    { "darkgray", Color { 169, 169, 169, 255 } },
    { "darkgrey", Color { 169, 169, 169, 255 } },
    { "darkred", Color { 139, 0, 0, 255 } },
    { "darkblue", Color { 0, 0, 139, 255 } },
    { "darkgreen", Color { 0, 100, 0, 255 } },
    { "darkorange", Color { 255, 140, 0, 255 } },
    { "darkviolet", Color { 148, 0, 211, 255 } },
    { "dimgray", Color { 105, 105, 105, 255 } },
    { "dimgrey", Color { 105, 105, 105, 255 } },
    { "gainsboro", Color { 220, 220, 220, 255 } },
    { "whitesmoke", Color { 245, 245, 245, 255 } },
    { "aliceblue", Color { 240, 248, 255, 255 } },
    { "ghostwhite", Color { 248, 248, 255, 255 } },
    { "royalblue", Color { 65, 105, 225, 255 } },
    { "steelblue", Color { 70, 130, 180, 255 } },
    { "dodgerblue", Color { 30, 144, 255, 255 } },
    { "cornflowerblue", Color { 100, 149, 237, 255 } },
    { "midnightblue", Color { 25, 25, 112, 255 } },
    { "slategray", Color { 112, 128, 144, 255 } },
    { "slategrey", Color { 112, 128, 144, 255 } },
    { "forestgreen", Color { 34, 139, 34, 255 } },
    { "seagreen", Color { 46, 139, 87, 255 } },
    { "goldenrod", Color { 218, 165, 32, 255 } },
    { "firebrick", Color { 178, 34, 34, 255 } },
    { "rebeccapurple", Color { 102, 51, 153, 255 } },
    { "antiquewhite", Color { 250, 235, 215, 255 } },
    { "aquamarine", Color { 127, 255, 212, 255 } },
    { "azure", Color { 240, 255, 255, 255 } },
    { "bisque", Color { 255, 228, 196, 255 } },
    { "blanchedalmond", Color { 255, 235, 205, 255 } },
    { "blueviolet", Color { 138, 43, 226, 255 } },
    { "burlywood", Color { 222, 184, 135, 255 } },
    { "cadetblue", Color { 95, 158, 160, 255 } },
    { "chartreuse", Color { 127, 255, 0, 255 } },
    { "cornsilk", Color { 255, 248, 220, 255 } },
    { "darkcyan", Color { 0, 139, 139, 255 } },
    { "darkgoldenrod", Color { 184, 134, 11, 255 } },
    { "darkkhaki", Color { 189, 183, 107, 255 } },
    { "darkmagenta", Color { 139, 0, 139, 255 } },
    { "darkolivegreen", Color { 85, 107, 47, 255 } },
    { "darkorchid", Color { 153, 50, 204, 255 } },
    { "darksalmon", Color { 233, 150, 122, 255 } },
    { "darkseagreen", Color { 143, 188, 143, 255 } },
    { "darkslateblue", Color { 72, 61, 139, 255 } },
    { "darkslategray", Color { 47, 79, 79, 255 } },
    { "darkslategrey", Color { 47, 79, 79, 255 } },
    { "darkturquoise", Color { 0, 206, 209, 255 } },
    { "deeppink", Color { 255, 20, 147, 255 } },
    { "deepskyblue", Color { 0, 191, 255, 255 } },
    { "floralwhite", Color { 255, 250, 240, 255 } },
    { "greenyellow", Color { 173, 255, 47, 255 } },
    { "honeydew", Color { 240, 255, 240, 255 } },
    { "hotpink", Color { 255, 105, 180, 255 } },
    { "indianred", Color { 205, 92, 92, 255 } },
    { "lavenderblush", Color { 255, 240, 245, 255 } },
    { "lawngreen", Color { 124, 252, 0, 255 } },
    { "lemonchiffon", Color { 255, 250, 205, 255 } },
    { "lightcoral", Color { 240, 128, 128, 255 } },
    { "lightcyan", Color { 224, 255, 255, 255 } },
    { "lightgoldenrodyellow", Color { 250, 250, 210, 255 } },
    { "lightpink", Color { 255, 182, 193, 255 } },
    { "lightsalmon", Color { 255, 160, 122, 255 } },
    { "lightseagreen", Color { 32, 178, 170, 255 } },
    { "lightskyblue", Color { 135, 206, 250, 255 } },
    { "lightslategray", Color { 119, 136, 153, 255 } },
    { "lightslategrey", Color { 119, 136, 153, 255 } },
    { "lightsteelblue", Color { 176, 196, 222, 255 } },
    { "limegreen", Color { 50, 205, 50, 255 } },
    { "linen", Color { 250, 240, 230, 255 } },
    { "mediumaquamarine", Color { 102, 205, 170, 255 } },
    { "mediumblue", Color { 0, 0, 205, 255 } },
    { "mediumorchid", Color { 186, 85, 211, 255 } },
    { "mediumpurple", Color { 147, 112, 219, 255 } },
    { "mediumseagreen", Color { 60, 179, 113, 255 } },
    { "mediumslateblue", Color { 123, 104, 238, 255 } },
    { "mediumspringgreen", Color { 0, 250, 154, 255 } },
    { "mediumturquoise", Color { 72, 209, 204, 255 } },
    { "mediumvioletred", Color { 199, 21, 133, 255 } },
    { "mintcream", Color { 245, 255, 250, 255 } },
    { "mistyrose", Color { 255, 228, 225, 255 } },
    { "moccasin", Color { 255, 228, 181, 255 } },
    { "navajowhite", Color { 255, 222, 173, 255 } },
    { "oldlace", Color { 253, 245, 230, 255 } },
    { "olivedrab", Color { 107, 142, 35, 255 } },
    { "orangered", Color { 255, 69, 0, 255 } },
    { "palegoldenrod", Color { 238, 232, 170, 255 } },
    { "palegreen", Color { 152, 251, 152, 255 } },
    { "paleturquoise", Color { 175, 238, 238, 255 } },
    { "palevioletred", Color { 219, 112, 147, 255 } },
    { "papayawhip", Color { 255, 239, 213, 255 } },
    { "peachpuff", Color { 255, 218, 185, 255 } },
    { "peru", Color { 205, 133, 63, 255 } },
    { "powderblue", Color { 176, 224, 230, 255 } },
    { "rosybrown", Color { 188, 143, 143, 255 } },
    { "saddlebrown", Color { 139, 69, 19, 255 } },
    { "sandybrown", Color { 244, 164, 96, 255 } },
    { "seashell", Color { 255, 245, 238, 255 } },
    { "sienna", Color { 160, 82, 45, 255 } },
    { "slateblue", Color { 106, 90, 205, 255 } },
    { "springgreen", Color { 0, 255, 127, 255 } },
    { "thistle", Color { 216, 191, 216, 255 } },
    { "yellowgreen", Color { 154, 205, 50, 255 } },
};

int hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

std::optional<Color> parse_hex_color(std::string_view hex)
{
    auto const nibble = [&](std::size_t i) { return hex_nibble(hex[i]); };
    switch (hex.size()) {
    case 3:
    case 4: {
        int const r = nibble(0);
        int const g = nibble(1);
        int const b = nibble(2);
        int const a = hex.size() == 4 ? nibble(3) : 15;
        if (r < 0 || g < 0 || b < 0 || a < 0)
            return std::nullopt;
        return Color { static_cast<std::uint8_t>(r * 17), static_cast<std::uint8_t>(g * 17),
            static_cast<std::uint8_t>(b * 17), static_cast<std::uint8_t>(a * 17) };
    }
    case 6:
    case 8: {
        int parts[4] = { 0, 0, 0, 255 };
        for (std::size_t i = 0; i * 2 < hex.size(); ++i) {
            int const high = nibble(i * 2);
            int const low = nibble(i * 2 + 1);
            if (high < 0 || low < 0)
                return std::nullopt;
            parts[i] = high * 16 + low;
        }
        return Color { static_cast<std::uint8_t>(parts[0]), static_cast<std::uint8_t>(parts[1]),
            static_cast<std::uint8_t>(parts[2]), static_cast<std::uint8_t>(parts[3]) };
    }
    default:
        return std::nullopt;
    }
}

std::uint8_t clamp_channel(double value)
{
    if (value < 0)
        return 0;
    if (value > 255)
        return 255;
    return static_cast<std::uint8_t>(value + 0.5);
}

std::optional<Color> parse_color_component(ComponentValue const& value, Color current);

// Any color, before it is mapped into sRGB's gamut: the spaces past sRGB
// keep what sRGB cannot show, the rest are their 8-bit selves.
constexpr std::string_view color_functions[] = { "rgb", "rgba", "hsl", "hsla", "hwb", "lab", "lch", "oklab", "oklch", "color" };

// A color function whose channels were worked out: what the math functions
// in it came to, and in the relative form (css-color-5 §4) the other
// color's channels in place of their keywords, with `from` taken off.
struct ColorTerms {
    FunctionValue function;
    bool relative = false;
};
std::optional<ColorTerms> color_terms(FunctionValue const& function, Color current);

std::optional<ColorF> parse_color_component_wide(ComponentValue const& value, Color current)
{
    if (value.is_function()) {
        if (std::optional<ColorTerms> const terms = color_terms(value.function(), current)) {
            if (terms->relative) {
                std::vector<ComponentValue const*> items;
                for (ComponentValue const& item : terms->function.values) {
                    if (!item.is_token(Token::Type::Whitespace))
                        items.push_back(&item);
                }
                return parse_relative_color(terms->function.name, items);
            }
            return parse_color_component_wide(ComponentValue { terms->function }, current);
        }
    }
    if (value.is_function() && is_color_space_function(value.function().name)) {
        std::function<std::optional<ColorF>(ComponentValue const&)> nested;
        nested = [&](ComponentValue const& inner) { return parse_color_component_wide(inner, current); };
        return parse_color_function(value.function(), nested);
    }
    std::optional<Color> const plain = parse_color_component(value, current);
    return plain ? std::optional<ColorF>(to_color_f(*plain)) : std::nullopt;
}

// rgb()/rgba(), modern or legacy syntax. `current` feeds currentcolor.
std::optional<Color> parse_color_component(ComponentValue const& value, Color current)
{
    if (value.is_token(Token::Type::Hash))
        return parse_hex_color(value.token().value);
    if (value.is_token(Token::Type::Ident)) {
        std::string_view const name = value.token().value;
        if (ascii_ci_equals(name, "transparent"))
            return Color { 0, 0, 0, 0 };
        if (ascii_ci_equals(name, "currentcolor"))
            return current;
        for (NamedColor const& entry : named_colors) {
            if (ascii_ci_equals(name, entry.name))
                return entry.color;
        }
        // The system colors (css-color-4 §6.2), as Chrome and Firefox have
        // them on a light page, the deprecated names (§A) as the ones they
        // now stand for.
        static constexpr NamedColor system_colors[] = {
            { "canvas", Color::rgb(255, 255, 255) }, { "canvastext", Color::rgb(0, 0, 0) }, { "linktext", Color::rgb(0, 0, 238) },
            { "visitedtext", Color::rgb(85, 26, 139) }, { "activetext", Color::rgb(255, 0, 0) }, { "buttonface", Color::rgb(239, 239, 239) },
            { "buttontext", Color::rgb(0, 0, 0) }, { "buttonborder", Color::rgb(118, 118, 118) }, { "field", Color::rgb(255, 255, 255) },
            { "fieldtext", Color::rgb(0, 0, 0) }, { "highlight", Color::rgb(0, 120, 215) }, { "highlighttext", Color::rgb(255, 255, 255) },
            { "selecteditem", Color::rgb(0, 120, 215) }, { "selecteditemtext", Color::rgb(255, 255, 255) }, { "mark", Color::rgb(255, 255, 0) },
            { "marktext", Color::rgb(0, 0, 0) }, { "graytext", Color::rgb(128, 128, 128) }, { "accentcolor", Color::rgb(0, 117, 255) },
            { "accentcolortext", Color::rgb(255, 255, 255) },
            { "activeborder", Color::rgb(118, 118, 118) }, { "activecaption", Color::rgb(255, 255, 255) }, { "appworkspace", Color::rgb(255, 255, 255) },
            { "background", Color::rgb(255, 255, 255) }, { "buttonhighlight", Color::rgb(239, 239, 239) }, { "buttonshadow", Color::rgb(239, 239, 239) },
            { "captiontext", Color::rgb(0, 0, 0) }, { "inactiveborder", Color::rgb(118, 118, 118) }, { "inactivecaption", Color::rgb(255, 255, 255) },
            { "inactivecaptiontext", Color::rgb(128, 128, 128) }, { "infobackground", Color::rgb(255, 255, 255) }, { "infotext", Color::rgb(0, 0, 0) },
            { "menu", Color::rgb(255, 255, 255) }, { "menutext", Color::rgb(0, 0, 0) }, { "scrollbar", Color::rgb(255, 255, 255) },
            { "threeddarkshadow", Color::rgb(118, 118, 118) }, { "threedface", Color::rgb(239, 239, 239) }, { "threedhighlight", Color::rgb(118, 118, 118) },
            { "threedlightshadow", Color::rgb(118, 118, 118) }, { "threedshadow", Color::rgb(118, 118, 118) }, { "window", Color::rgb(255, 255, 255) },
            { "windowframe", Color::rgb(118, 118, 118) }, { "windowtext", Color::rgb(0, 0, 0) },
        };
        // And on an element whose used color scheme is dark
        // (css-color-adjust-1 §2), in the same order.
        static constexpr NamedColor dark_system_colors[] = {
            { "canvas", Color::rgb(18, 18, 18) }, { "canvastext", Color::rgb(255, 255, 255) }, { "linktext", Color::rgb(158, 158, 255) },
            { "visitedtext", Color::rgb(208, 173, 240) }, { "activetext", Color::rgb(255, 158, 158) }, { "buttonface", Color::rgb(107, 107, 107) },
            { "buttontext", Color::rgb(255, 255, 255) }, { "buttonborder", Color::rgb(195, 195, 195) }, { "field", Color::rgb(59, 59, 59) },
            { "fieldtext", Color::rgb(255, 255, 255) }, { "highlight", Color::rgb(0, 120, 215) }, { "highlighttext", Color::rgb(255, 255, 255) },
            { "selecteditem", Color::rgb(0, 120, 215) }, { "selecteditemtext", Color::rgb(255, 255, 255) }, { "mark", Color::rgb(255, 255, 0) },
            { "marktext", Color::rgb(0, 0, 0) }, { "graytext", Color::rgb(128, 128, 128) }, { "accentcolor", Color::rgb(153, 200, 255) },
            { "accentcolortext", Color::rgb(0, 0, 0) },
            { "activeborder", Color::rgb(195, 195, 195) }, { "activecaption", Color::rgb(18, 18, 18) }, { "appworkspace", Color::rgb(18, 18, 18) },
            { "background", Color::rgb(18, 18, 18) }, { "buttonhighlight", Color::rgb(107, 107, 107) }, { "buttonshadow", Color::rgb(107, 107, 107) },
            { "captiontext", Color::rgb(255, 255, 255) }, { "inactiveborder", Color::rgb(195, 195, 195) }, { "inactivecaption", Color::rgb(18, 18, 18) },
            { "inactivecaptiontext", Color::rgb(128, 128, 128) }, { "infobackground", Color::rgb(18, 18, 18) }, { "infotext", Color::rgb(255, 255, 255) },
            { "menu", Color::rgb(18, 18, 18) }, { "menutext", Color::rgb(255, 255, 255) }, { "scrollbar", Color::rgb(18, 18, 18) },
            { "threeddarkshadow", Color::rgb(195, 195, 195) }, { "threedface", Color::rgb(107, 107, 107) }, { "threedhighlight", Color::rgb(195, 195, 195) },
            { "threedlightshadow", Color::rgb(195, 195, 195) }, { "threedshadow", Color::rgb(195, 195, 195) }, { "window", Color::rgb(18, 18, 18) },
            { "windowframe", Color::rgb(195, 195, 195) }, { "windowtext", Color::rgb(255, 255, 255) },
        };
        static_assert(std::size(system_colors) == std::size(dark_system_colors));
        for (std::size_t i = 0; i < std::size(system_colors); ++i) {
            if (ascii_ci_equals(name, system_colors[i].name))
                return dark_colors() ? dark_system_colors[i].color : system_colors[i].color;
        }
        return std::nullopt;
    }
    if (value.is_function()) {
        FunctionValue const& function = value.function();
        if (std::optional<ColorTerms> const terms = color_terms(function, current)) {
            std::optional<ColorF> const color = parse_color_component_wide(value, current);
            return color ? std::optional<Color>(to_display_color(*color)) : std::nullopt;
        }
        bool const is_hsl = ascii_ci_equals(function.name, "hsl") || ascii_ci_equals(function.name, "hsla");
        bool const is_rgb = ascii_ci_equals(function.name, "rgb") || ascii_ci_equals(function.name, "rgba");
        // The other spaces, color-mix() and light-dark() (css-color-4/5):
        // worked in floating point, any color syntax inside, then mapped
        // into sRGB's gamut.
        if (is_color_space_function(function.name)) {
            std::optional<ColorF> const color = parse_color_component_wide(value, current);
            return color ? std::optional<Color>(to_display_color(*color)) : std::nullopt;
        }
        if (!is_hsl && !is_rgb)
            return std::nullopt;
        // CSS Color 4 §5.1 and §7.1: the legacy form, three or four values
        // separated by commas with no `none` and no slash (rgb's channels all
        // numbers or all percentages, hsl's saturation and lightness
        // percentages); or the modern one, three values separated by
        // whitespace, each a number, a percentage or `none`, then optionally a
        // slash and the alpha. Anything else is not a color.
        std::vector<ComponentValue const*> items;
        bool legacy = false;
        for (ComponentValue const& argument : function.values) {
            if (argument.is_token(Token::Type::Whitespace))
                continue;
            if (argument.is_token(Token::Type::Comma))
                legacy = true;
            items.push_back(&argument);
        }
        std::vector<ComponentValue const*> operands;
        if (legacy) {
            for (std::size_t i = 0; i < items.size(); ++i) {
                bool const want_comma = i % 2 == 1;
                if (items[i]->is_token(Token::Type::Comma) != want_comma)
                    return std::nullopt;
                if (!want_comma)
                    operands.push_back(items[i]);
            }
            if (items.size() % 2 == 0 || (operands.size() != 3 && operands.size() != 4))
                return std::nullopt;
        } else {
            std::size_t slash = items.size();
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (items[i]->is_token(Token::Type::Delim) && items[i]->token().delim == U'/') {
                    slash = i;
                    break;
                }
            }
            bool const plain = slash == items.size() && items.size() == 3;
            bool const with_alpha = slash == 3 && items.size() == 5;
            if (!plain && !with_alpha)
                return std::nullopt;
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (i != slash)
                    operands.push_back(items[i]);
            }
        }
        for (ComponentValue const* operand : operands) {
            if (!operand->is_token())
                return std::nullopt;
            Token const& token = operand->token();
            if (token.type == Token::Type::Ident && (legacy || !ascii_ci_equals(token.value, "none")))
                return std::nullopt;
        }
        auto const is_none = [](ComponentValue const* operand) { return operand->token().type == Token::Type::Ident; };
        // The alpha: a number 0..1 or a percentage, as a fraction.
        std::optional<double> alpha;
        if (operands.size() == 4) {
            Token const& token = operands[3]->token();
            if (is_none(operands[3]))
                alpha = 0.0;
            else if (token.type == Token::Type::Number)
                alpha = token.numeric_value;
            else if (token.type == Token::Type::Percentage)
                alpha = token.numeric_value / 100.0;
            else
                return std::nullopt;
        }
        if (is_hsl) {
            // The hue an angle (a bare number is degrees), then saturation
            // and lightness, then CSS Color 4's conversion.
            double parts[4] = { 0, 0, 0, 1 };
            Token const& hue_token = operands[0]->token();
            if (is_none(operands[0])) {
                parts[0] = 0;
            } else if (hue_token.type == Token::Type::Number) {
                parts[0] = hue_token.numeric_value;
            } else if (hue_token.type == Token::Type::Dimension) {
                if (ascii_ci_equals(hue_token.unit, "deg"))
                    parts[0] = hue_token.numeric_value;
                else if (ascii_ci_equals(hue_token.unit, "grad"))
                    parts[0] = hue_token.numeric_value * 360.0 / 400.0;
                else if (ascii_ci_equals(hue_token.unit, "rad"))
                    parts[0] = hue_token.numeric_value * 180.0 / 3.14159265358979323846;
                else if (ascii_ci_equals(hue_token.unit, "turn"))
                    parts[0] = hue_token.numeric_value * 360.0;
                else
                    return std::nullopt;
            } else {
                return std::nullopt;
            }
            for (std::size_t i = 1; i < 3; ++i) {
                Token const& token = operands[i]->token();
                if (is_none(operands[i]))
                    parts[i] = 0;
                else if (token.type == Token::Type::Percentage || (!legacy && token.type == Token::Type::Number))
                    parts[i] = token.numeric_value;
                else
                    return std::nullopt;
            }
            bool const alpha_seen = alpha.has_value();
            parts[3] = alpha.value_or(1.0);
            double hue = parts[0];
            hue = hue - 360.0 * static_cast<double>(static_cast<long long>(hue / 360.0));
            if (hue < 0)
                hue += 360.0;
            double const saturation = std::clamp(parts[1], 0.0, 100.0) / 100.0;
            double const lightness = std::clamp(parts[2], 0.0, 100.0) / 100.0;
            auto const channel = [&](double n) {
                double k = n + hue / 30.0;
                k = k - 12.0 * static_cast<double>(static_cast<long long>(k / 12.0));
                double const a = saturation * std::min(lightness, 1.0 - lightness);
                double const m = std::max(-1.0, std::min({ k - 3.0, 9.0 - k, 1.0 }));
                return (lightness - a * m) * 255.0;
            };
            return Color { clamp_channel(channel(0)), clamp_channel(channel(8)), clamp_channel(channel(4)),
                alpha_seen ? clamp_channel(parts[3] * 255.0) : std::uint8_t { 255 } };
        }
        double channels[3] = { 0, 0, 0 };
        bool any_percentage = false;
        bool any_number = false;
        for (std::size_t i = 0; i < 3; ++i) {
            Token const& token = operands[i]->token();
            if (is_none(operands[i])) {
                channels[i] = 0;
            } else if (token.type == Token::Type::Number) {
                channels[i] = token.numeric_value;
                any_number = true;
            } else if (token.type == Token::Type::Percentage) {
                channels[i] = token.numeric_value * 255.0 / 100.0;
                any_percentage = true;
            } else {
                return std::nullopt;
            }
        }
        if (legacy && any_number && any_percentage)
            return std::nullopt;
        return Color { clamp_channel(channels[0]), clamp_channel(channels[1]), clamp_channel(channels[2]),
            alpha ? clamp_channel(*alpha * 255.0) : std::uint8_t { 255 } };
    }
    return std::nullopt;
}

struct LengthContext {
    float font_size = 16;
    float root_font_size = 16;
    float viewport_width = 1024;
    float viewport_height = 768;
    // One `ex` and one `ch` in px: the x-height of the first available face,
    // and the advance of its "0", at this font size. Half the font size when
    // the face does not say — the fallback the specification names. Measured
    // when a length in one of them is met, and not before.
    struct FontRatios const* ratios = nullptr;
    float ex_size() const;
    float ch_size() const;
    // Device px per CSS px: what an absolute length is multiplied by. The
    // relative units above are already in device px.
    float device_scale = 1;
    // Noted when a length is taken against the viewport — its width (vw),
    // its height (vh), or both (vmin, vmax): a style that did so is a style
    // that side of the viewport changes. Bit 1 the width, bit 2 the height.
    unsigned* used_viewport = nullptr;
    // The container query lengths (css-conditional-5 §5.1): one cq unit —
    // 'w', 'h', 'i', 'b', 'n' (cqmin) or 'x' (cqmax) — in px, measured from
    // the element being styled; none set answers the small viewport's.
    float (*container_length)(void const* source, char unit) = nullptr;
    void const* container_source = nullptr;
    // What `lh` and `rlh` stand for (css-values-4 §6.1.1): the line height
    // of the element, with the font size it was set at, and of the root.
    LineHeight line = {};
    float line_font_size = 16;
    LineHeight root_line = {};
    bool root_vertical = false; // the root element's lines run down the page
    float lh_size(bool root) const;
};

// How much of a font size one `ex` and one `ch` are, for a face: ratios, not
// pixels, because they depend on the face and not on the size it is used at.
// The face is the one a style names, and it is measured the first time one
// of the two is read: measuring asks for the face, and a face a page
// declared is fetched when something asks for it — which a style with no
// length in either unit never does.
struct FontRatios {
    FontRatios() = default;
    explicit FontRatios(ComputedStyle const& style)
        : m_families(style.font_family)
        , m_weight(style.font_weight)
        , m_stretch(style.font_stretch)
        , m_italic(style.slanted())
        , m_measured(false)
    {
    }
    float ex() const
    {
        measure();
        return m_ex;
    }
    float ch() const
    {
        measure();
        return m_ch;
    }
    // What `line-height: normal` comes to.
    float line() const
    {
        measure();
        return m_line;
    }
    // Whether a face was asked for and measured: what the ratios are then
    // follows from the fonts the page has at that moment.
    bool asked_a_face() const { return m_asked; }

private:
    // A face that does not say its x-height, and one with no "0", keep the
    // halves the specification falls back to.
    void measure() const
    {
        if (m_measured)
            return;
        m_measured = true;
        m_asked = true;
        text::FontRequest request;
        if (m_families)
            request.families = *m_families;
        request.weight = m_weight;
        request.stretch = m_stretch;
        request.italic = m_italic;
        text::Face const& face = text::FontManager::instance().resolve(request).primary();
        // Measured at a size large enough that the division keeps its digits.
        constexpr float probe = 1024;
        text::FaceMetrics const metrics = face.metrics(probe);
        if (float const x = metrics.x_height; x > 0)
            m_ex = x / probe;
        if (float const tall = metrics.ascent + metrics.descent + metrics.line_gap; tall > 0)
            m_line = tall / probe;
        if (float const zero = face.advance(face.glyph_index(U'0'), probe); zero > 0)
            m_ch = zero / probe;
    }

    std::shared_ptr<std::vector<std::string> const> m_families;
    int m_weight = 400;
    int m_stretch = 100;
    bool m_italic = false;
    mutable bool m_measured = true; // one made from no style is the halves
    mutable bool m_asked = false;
    mutable float m_ex = 0.5f;
    mutable float m_ch = 0.5f;
    mutable float m_line = 1.2f;
};

float LengthContext::ex_size() const
{
    return font_size * (ratios ? ratios->ex() : 0.5f);
}

float LengthContext::lh_size(bool root) const
{
    LineHeight const& height = root ? root_line : line;
    float const size = root ? root_font_size : line_font_size;
    switch (height.kind) {
    case LineHeight::Kind::Px: return height.value;
    case LineHeight::Kind::Number: return size * height.value;
    case LineHeight::Kind::Normal: break;
    }
    return size * (ratios ? ratios->line() : 1.2f);
}

float LengthContext::ch_size() const
{
    return font_size * (ratios ? ratios->ch() : 0.5f);
}

std::optional<LengthPercent> parse_length_percent(ComponentValue const& value,
    LengthContext const& context, bool allow_auto, bool allow_percent = true);

std::string lowercase_name(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char const c : text)
        out += static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    return out;
}

// What the number a math function came to carries in its token's unit, so
// that a calc(0) is not taken for the 0 a length may be written as.
constexpr std::string_view calculated_number = "calc";

// An angle written as one token, in degrees; a bare zero is one.
std::optional<float> angle_token(ComponentValue const& value)
{
    if (value.is_token(Token::Type::Number))
        return value.token().numeric_value == 0 ? std::optional<float>(0.0f) : std::nullopt;
    if (!value.is_token(Token::Type::Dimension))
        return std::nullopt;
    auto const number = static_cast<float>(value.token().numeric_value);
    std::string_view const unit = value.token().unit;
    if (ascii_ci_equals(unit, "deg"))
        return number;
    if (ascii_ci_equals(unit, "grad"))
        return number * 0.9f;
    if (ascii_ci_equals(unit, "rad"))
        return number * 180.0f / 3.14159265f;
    if (ascii_ci_equals(unit, "turn"))
        return number * 360.0f;
    return std::nullopt;
}

// calc(), min(), max() and clamp() over lengths and percentages: a sum of
// products of lengths, percentages and numbers, with parentheses and the
// four functions nested. A value is pixels plus a percentage, or a bare
// number (a factor). Comparisons need all arms in one currency — pixels
// alone or percentages alone. Asked for angles instead, the dimensions it
// takes are angles and `px` holds their degrees.
struct CalcValue {
    float px = 0;
    float percent = 0;
    bool number = false; // a unitless number: only a factor
    float scalar = 0;
    std::uint32_t expression = 0; // when set, the length is this alone
};

// Which anchor functions the property being read takes (css-anchor-position-1
// §2.2, §3.1): 1 anchor() (the insets), 2 anchor-size() (sizes, insets,
// margins). Set by the cascade around each declaration.
thread_local unsigned t_anchor_functions = 0;
// The tree of the sheet it is from, for the names in it, which are
// tree-scoped: asked only when there is one, since a style that depends on
// its tree is not shared between elements.
struct AnchorTree {
    dom::Node const* (*find)(void const*) = nullptr;
    void const* of = nullptr;
    dom::Node const* operator()() const { return find ? find(of) : nullptr; }
};
thread_local AnchorTree t_anchor_tree;

bool is_anchor_function(std::string_view name)
{
    if ((t_anchor_functions & 3u) == 0)
        return false;
    return (t_anchor_functions & 1u) != 0 && ascii_ci_equals(name, "anchor") ? true
        : (t_anchor_functions & 2u) != 0 && ascii_ci_equals(name, "anchor-size");
}

class CalcEvaluator {
public:
    CalcEvaluator(std::vector<ComponentValue const*> items, LengthContext const& context, bool allow_percent,
        bool angles = false)
        : m_items(std::move(items))
        , m_context(context)
        , m_allow_percent(allow_percent)
        , m_angles(angles)
    {
    }
    // The context is kept by reference: a temporary would be gone before
    // whole() reads it.
    CalcEvaluator(std::vector<ComponentValue const*>, LengthContext&&, bool, bool = false) = delete;

    // A length as an expression: what is compared, or added to one.
    static std::optional<std::uint32_t> as_expression(CalcValue const& value)
    {
        if (value.expression != 0)
            return value.expression;
        return keep_expression({ LengthExpression::Op::Leaf, value.px, value.percent });
    }
    static std::optional<CalcValue> made_of(LengthExpression::Op op, std::vector<CalcValue> const& values, float factor = 1)
    {
        LengthExpression expression;
        expression.op = op;
        expression.factor = factor;
        for (CalcValue const& value : values) {
            std::optional<std::uint32_t> const argument = as_expression(value);
            if (!argument)
                return std::nullopt;
            expression.arguments.push_back(*argument);
        }
        std::optional<std::uint32_t> const kept = keep_expression(std::move(expression));
        if (!kept)
            return std::nullopt;
        CalcValue result;
        result.expression = *kept;
        return result;
    }
    static std::optional<CalcValue> scaled(CalcValue value, float factor)
    {
        if (factor == 1)
            return value;
        if (value.expression != 0)
            return made_of(LengthExpression::Op::Scale, { value }, factor);
        value.px *= factor;
        value.percent *= factor;
        value.scalar *= factor;
        return value;
    }

    std::optional<CalcValue> whole()
    {
        std::optional<CalcValue> const result = sum();
        if (!result || m_at != m_items.size())
            return std::nullopt;
        return result;
    }

private:
    bool is_delim(char32_t which) const
    {
        return m_at < m_items.size() && m_items[m_at]->is_token(Token::Type::Delim)
            && m_items[m_at]->token().delim == which;
    }

    std::optional<CalcValue> sum()
    {
        std::optional<CalcValue> left = product();
        if (!left)
            return std::nullopt;
        while (is_delim(U'+') || is_delim(U'-')) {
            bool const minus = is_delim(U'-');
            ++m_at;
            std::optional<CalcValue> const right = product();
            if (!right || left->number != right->number)
                return std::nullopt;
            float const sign = minus ? -1.0f : 1.0f;
            if (left->expression != 0 || right->expression != 0) {
                std::optional<CalcValue> const addend = scaled(*right, sign);
                left = addend ? made_of(LengthExpression::Op::Sum, { *left, *addend }) : std::nullopt;
                if (!left)
                    return std::nullopt;
                continue;
            }
            left->px += sign * right->px;
            left->percent += sign * right->percent;
            left->scalar += sign * right->scalar;
        }
        return left;
    }

    std::optional<CalcValue> product()
    {
        std::optional<CalcValue> left = unit();
        if (!left)
            return std::nullopt;
        while (is_delim(U'*') || is_delim(U'/')) {
            bool const divide = is_delim(U'/');
            ++m_at;
            std::optional<CalcValue> const right = unit();
            if (!right)
                return std::nullopt;
            if (divide) {
                if (!right->number || right->scalar == 0)
                    return std::nullopt;
                if (left->expression != 0) {
                    left = scaled(*left, 1 / right->scalar);
                } else {
                    left->px /= right->scalar;
                    left->percent /= right->scalar;
                    left->scalar /= right->scalar;
                }
            } else if (right->number) {
                left = scaled(*left, right->scalar);
            } else if (left->number) {
                left = scaled(*right, left->scalar);
            } else {
                return std::nullopt; // a length times a length
            }
            if (!left)
                return std::nullopt;
        }
        return left;
    }

    std::optional<CalcValue> unit()
    {
        if (m_at >= m_items.size())
            return std::nullopt;
        ComponentValue const& value = *m_items[m_at];
        if (value.is_block() && value.block().open == Token::Type::OpenParen) {
            ++m_at;
            CalcEvaluator inner(significant(value.block().values), m_context, m_allow_percent, m_angles);
            return inner.whole();
        }
        if (value.is_function()) {
            ++m_at;
            return function(value.function());
        }
        if (value.is_token(Token::Type::Number)) {
            ++m_at;
            CalcValue number;
            number.number = true;
            number.scalar = static_cast<float>(value.token().numeric_value);
            return number;
        }
        if (value.is_token(Token::Type::Ident)) {
            std::string const word = lowercase_name(value.token().value);
            CalcValue number;
            number.number = true;
            if (word == "pi")
                number.scalar = 3.14159265358979f;
            else if (word == "e")
                number.scalar = 2.71828182845905f;
            else if (word == "infinity" || word == "-infinity")
                number.scalar = (word[0] == '-' ? -1.0f : 1.0f) * std::numeric_limits<float>::max();
            else
                return std::nullopt;
            ++m_at;
            return number;
        }
        if (m_angles) {
            std::optional<float> const degrees = angle_token(value);
            if (!degrees)
                return std::nullopt;
            ++m_at;
            CalcValue result;
            result.px = *degrees;
            return result;
        }
        std::optional<LengthPercent> const length = parse_length_percent(value, m_context, false, m_allow_percent);
        if (!length)
            return std::nullopt;
        ++m_at;
        CalcValue result;
        if (length->kind == LengthPercent::Kind::Percent)
            result.percent = length->value;
        else if (length->kind == LengthPercent::Kind::Calc) {
            result.px = length->value;
            result.percent = length->percent;
        } else if (length->kind == LengthPercent::Kind::Math)
            result.expression = length->expression;
        else
            result.px = length->value;
        return result;
    }

    // anchor( <anchor-name>? && <anchor-side>, <length-percentage>? ) and
    // anchor-size( [ <anchor-name> || <anchor-size> ]? , <length-percentage>? ).
    std::optional<CalcValue> anchor_function(bool size, std::vector<std::vector<ComponentValue const*>> arguments)
    {
        if (arguments.size() > 2 || (arguments.size() == 2 && arguments[1].empty()))
            return std::nullopt;
        AnchorQuery query;
        bool named = false;
        bool chosen = false;
        // anchor-size() may be its fallback alone.
        bool const alone = size && arguments.size() == 1 && arguments[0].size() == 1 && !arguments[0][0]->is_token(Token::Type::Ident);
        for (ComponentValue const* word : alone ? std::vector<ComponentValue const*> {} : arguments[0]) {
            if (word->is_token(Token::Type::Ident) && word->token().value.starts_with("--") && word->token().value.size() > 2) {
                if (named)
                    return std::nullopt;
                query.name = word->token().value;
                query.tree = t_anchor_tree();
                named = true;
                continue;
            }
            if (chosen)
                return std::nullopt;
            chosen = true;
            if (!size && word->is_token(Token::Type::Percentage)) {
                query.side = AnchorQuery::Side::Percent;
                query.percent = static_cast<float>(word->token().numeric_value);
                continue;
            }
            if (!size && word->is_function()) {
                CalcEvaluator inner({ word }, m_context, true);
                std::optional<CalcValue> const percent = inner.whole();
                if (!percent || percent->number || percent->expression != 0 || percent->px != 0)
                    return std::nullopt;
                query.side = AnchorQuery::Side::Percent;
                query.percent = percent->percent;
                query.percent_in_calc = true;
                continue;
            }
            if (!word->is_token(Token::Type::Ident))
                return std::nullopt;
            std::string const keyword = lowercase_name(word->token().value);
            if (size) {
                static constexpr std::pair<std::string_view, AnchorQuery::Size> sizes[] = { { "width", AnchorQuery::Size::Width },
                    { "height", AnchorQuery::Size::Height }, { "block", AnchorQuery::Size::Block }, { "inline", AnchorQuery::Size::Inline },
                    { "self-block", AnchorQuery::Size::SelfBlock }, { "self-inline", AnchorQuery::Size::SelfInline } };
                auto const found = std::find_if(std::begin(sizes), std::end(sizes), [&](auto const& entry) { return entry.first == keyword; });
                if (found == std::end(sizes))
                    return std::nullopt;
                query.size = found->second;
                continue;
            }
            static constexpr std::pair<std::string_view, AnchorQuery::Side> sides[] = { { "top", AnchorQuery::Side::Top },
                { "right", AnchorQuery::Side::Right }, { "bottom", AnchorQuery::Side::Bottom }, { "left", AnchorQuery::Side::Left },
                { "start", AnchorQuery::Side::Start }, { "end", AnchorQuery::Side::End }, { "self-start", AnchorQuery::Side::SelfStart },
                { "self-end", AnchorQuery::Side::SelfEnd }, { "center", AnchorQuery::Side::Center }, { "inside", AnchorQuery::Side::Inside },
                { "outside", AnchorQuery::Side::Outside } };
            auto const found = std::find_if(std::begin(sides), std::end(sides), [&](auto const& entry) { return entry.first == keyword; });
            if (found == std::end(sides))
                return std::nullopt;
            query.side = found->second;
        }
        if (!size && !chosen)
            return std::nullopt;
        if (size && !named && !chosen && arguments.size() == 2)
            return std::nullopt; // the fallback needs something before its comma
        if (alone)
            arguments = { {}, std::move(arguments[0]) };
        LengthExpression expression;
        expression.op = size ? LengthExpression::Op::AnchorSize : LengthExpression::Op::Anchor;
        std::optional<std::uint32_t> const kept_query = keep_anchor_query(std::move(query));
        if (!kept_query)
            return std::nullopt;
        expression.query = *kept_query;
        if (arguments.size() == 2) {
            CalcEvaluator fallback(arguments[1], m_context, true);
            std::optional<CalcValue> value = fallback.whole();
            // A bare 0 is a length.
            if (value && value->number && value->scalar == 0 && arguments[1].size() == 1 && arguments[1][0]->is_token(Token::Type::Number)
                && arguments[1][0]->token().unit != calculated_number)
                value = CalcValue {};
            if (!value || value->number)
                return std::nullopt;
            std::optional<std::uint32_t> const argument = as_expression(*value);
            if (!argument)
                return std::nullopt;
            expression.arguments.push_back(*argument);
        }
        std::optional<std::uint32_t> const kept = keep_expression(std::move(expression));
        if (!kept)
            return std::nullopt;
        CalcValue result;
        result.expression = *kept;
        return result;
    }

    std::optional<CalcValue> function(FunctionValue const& call)
    {
        std::string const name = lowercase_name(call.name);
        std::vector<std::vector<ComponentValue const*>> arguments(1);
        for (ComponentValue const* item : significant(call.values)) {
            if (item->is_token(Token::Type::Comma))
                arguments.emplace_back();
            else
                arguments.back().push_back(item);
        }
        if (is_anchor_function(name))
            return anchor_function(name == "anchor-size", arguments);
        // round() may name how it rounds first.
        LengthExpression::Op rounding = LengthExpression::Op::RoundNearest;
        if (name == "round" && arguments.size() > 1 && arguments[0].size() == 1 && arguments[0][0]->is_token(Token::Type::Ident)) {
            std::string const way = lowercase_name(arguments[0][0]->token().value);
            if (way == "up")
                rounding = LengthExpression::Op::RoundUp;
            else if (way == "down")
                rounding = LengthExpression::Op::RoundDown;
            else if (way == "to-zero")
                rounding = LengthExpression::Op::RoundToZero;
            else if (way != "nearest")
                return std::nullopt;
            arguments.erase(arguments.begin());
        }
        // clamp() may leave an end open.
        bool open_below = false;
        bool open_above = false;
        if (name == "clamp" && arguments.size() == 3) {
            open_below = arguments[0].size() == 1 && is_ident(arguments[0][0], "none");
            open_above = arguments[2].size() == 1 && is_ident(arguments[2][0], "none");
            if (open_below)
                arguments[0] = arguments[1];
            if (open_above)
                arguments[2] = arguments[1];
        }
        bool const of_angle = name == "sin" || name == "cos" || name == "tan";
        std::vector<CalcValue> values;
        for (std::vector<ComponentValue const*> const& argument : arguments) {
            CalcEvaluator inner(argument, m_context, of_angle ? false : m_allow_percent, of_angle || m_angles);
            std::optional<CalcValue> const value = inner.whole();
            if (!value)
                return std::nullopt;
            values.push_back(*value);
        }
        if (name == "calc")
            return values.size() == 1 ? std::optional<CalcValue>(values[0]) : std::nullopt;
        if (name != "min" && name != "max" && name != "clamp")
            return other_function(name, rounding, values);
        if (name == "clamp" ? values.size() != 3 : values.empty())
            return std::nullopt;
        // Comparable only in one currency.
        bool const pixels = std::all_of(values.begin(), values.end(),
            [](CalcValue const& v) { return !v.number && v.percent == 0 && v.expression == 0; });
        bool const percents = std::all_of(values.begin(), values.end(),
            [](CalcValue const& v) { return !v.number && v.px == 0 && v.expression == 0; });
        bool const numbers = std::all_of(values.begin(), values.end(), [](CalcValue const& v) { return v.number; });
        if (!pixels && !percents && !numbers) {
            // Lengths against percentages: layout decides.
            if (std::any_of(values.begin(), values.end(), [](CalcValue const& v) { return v.number; }))
                return std::nullopt;
            if (name != "clamp")
                return made_of(name == "min" ? LengthExpression::Op::Min : LengthExpression::Op::Max, values);
            // The lower end wins over the upper.
            std::optional<CalcValue> held = values[1];
            if (!open_above)
                held = made_of(LengthExpression::Op::Min, { *held, values[2] });
            if (held && !open_below)
                held = made_of(LengthExpression::Op::Max, { values[0], *held });
            return held;
        }
        auto const measure = [&](CalcValue const& v) { return numbers ? v.scalar : pixels ? v.px : v.percent; };
        CalcValue result = values[0];
        if (name == "min") {
            for (CalcValue const& v : values)
                if (measure(v) < measure(result))
                    result = v;
        } else if (name == "max") {
            for (CalcValue const& v : values)
                if (measure(v) > measure(result))
                    result = v;
        } else {
            result = values[1];
            if (measure(result) > measure(values[2]))
                result = values[2];
            if (measure(result) < measure(values[0]))
                result = values[0];
        }
        return result;
    }

    // The stepped, trigonometric, exponential and sign functions
    // (css-values-4 §10.3 to §10.6).
    std::optional<CalcValue> other_function(std::string const& name, LengthExpression::Op rounding, std::vector<CalcValue> const& values) const
    {
        using Op = LengthExpression::Op;
        auto const number = [](double value) -> std::optional<CalcValue> {
            if (std::isnan(value))
                value = 0;
            CalcValue result;
            result.number = true;
            result.scalar = static_cast<float>(std::clamp(value, -static_cast<double>(std::numeric_limits<float>::max()),
                static_cast<double>(std::numeric_limits<float>::max())));
            return result;
        };
        if (values.empty())
            return std::nullopt;
        bool const numbers = std::all_of(values.begin(), values.end(), [](CalcValue const& v) { return v.number; });
        if (!numbers && std::any_of(values.begin(), values.end(), [](CalcValue const& v) { return v.number; })
            && name != "sin" && name != "cos" && name != "tan")
            return std::nullopt;
        bool const plain = std::all_of(values.begin(), values.end(), [](CalcValue const& v) { return v.percent == 0 && v.expression == 0; });
        double const first = static_cast<double>(numbers ? values[0].scalar : values[0].px);
        if (name == "round" || name == "mod" || name == "rem") {
            Op const op = name == "mod" ? Op::Mod : name == "rem" ? Op::Rem : rounding;
            if (name == "round" && numbers && values.size() == 1)
                return number(static_cast<double>(apply_rounding(op, values[0].scalar, 1)));
            if (values.size() != 2)
                return std::nullopt;
            if (numbers)
                return number(static_cast<double>(apply_rounding(op, values[0].scalar, values[1].scalar)));
            if (!plain)
                return made_of(op, values);
            float const rounded = apply_rounding(op, values[0].px, values[1].px);
            CalcValue result;
            result.px = std::isnan(rounded) ? 0 : rounded;
            return result;
        }
        if (name == "abs") {
            if (values.size() != 1)
                return std::nullopt;
            if (numbers)
                return number(std::fabs(first));
            if (!plain)
                return made_of(Op::Abs, values);
            CalcValue result;
            result.px = std::fabs(values[0].px);
            return result;
        }
        if (name == "hypot") {
            if (!numbers && !plain)
                return made_of(Op::Hypot, values);
            double sum = 0;
            for (CalcValue const& v : values) {
                double const side = static_cast<double>(numbers ? v.scalar : v.px);
                sum += side * side;
            }
            if (numbers)
                return number(std::sqrt(sum));
            CalcValue result;
            result.px = static_cast<float>(std::sqrt(sum));
            return result;
        }
        if (name == "sign")
            return values.size() == 1 && plain ? number(first > 0 ? 1 : first < 0 ? -1 : 0) : std::nullopt;
        if (name == "progress") {
            // progress( value, from, to ) (css-values-5 §3.1): how far the
            // first is of the way from the second to the third, a number.
            if (values.size() != 3 || !plain)
                return std::nullopt;
            auto const of = [&](CalcValue const& v) { return static_cast<double>(numbers ? v.scalar : v.px); };
            double const span = of(values[2]) - of(values[1]);
            return number(span == 0 ? 0 : (of(values[0]) - of(values[1])) / span);
        }
        if (name == "sin" || name == "cos" || name == "tan") {
            if (values.size() != 1)
                return std::nullopt;
            // A bare number is radians.
            double const radians = values[0].number ? static_cast<double>(values[0].scalar) : static_cast<double>(values[0].px) * 3.14159265358979323846 / 180.0;
            return number(name == "sin" ? std::sin(radians) : name == "cos" ? std::cos(radians) : std::tan(radians));
        }
        if (name == "asin" || name == "acos" || name == "atan" || name == "atan2") {
            // These give an angle, where one is wanted.
            if (!m_angles || values.size() != (name == "atan2" ? 2u : 1u) || (name != "atan2" && !numbers))
                return std::nullopt;
            double const radians = name == "asin" ? std::asin(first)
                : name == "acos"                  ? std::acos(first)
                : name == "atan"                  ? std::atan(first)
                                                  : std::atan2(first, static_cast<double>(numbers ? values[1].scalar : values[1].px));
            CalcValue result;
            result.px = std::isnan(radians) ? 0 : static_cast<float>(radians * 180.0 / 3.14159265358979323846);
            return result;
        }
        if (!numbers)
            return std::nullopt;
        if (name == "pow")
            return values.size() == 2 ? number(std::pow(first, static_cast<double>(values[1].scalar))) : std::nullopt;
        if (name == "sqrt")
            return values.size() == 1 ? number(std::sqrt(first)) : std::nullopt;
        if (name == "exp")
            return values.size() == 1 ? number(std::exp(first)) : std::nullopt;
        if (name == "log") {
            if (values.size() > 2)
                return std::nullopt;
            return number(values.size() == 2 ? std::log(first) / std::log(static_cast<double>(values[1].scalar)) : std::log(first));
        }
        return std::nullopt;
    }

    std::vector<ComponentValue const*> m_items;
    std::size_t m_at = 0;
    LengthContext const& m_context;
    bool m_allow_percent;
    bool m_angles;
};

bool holds_percentage(ComponentValue const& value)
{
    if (value.is_token(Token::Type::Percentage))
        return true;
    if (value.is_function())
        return std::any_of(value.function().values.begin(), value.function().values.end(), [](ComponentValue const& inner) { return holds_percentage(inner); });
    if (value.is_block())
        return std::any_of(value.block().values.begin(), value.block().values.end(), [](ComponentValue const& inner) { return holds_percentage(inner); });
    return false;
}

std::optional<LengthPercent> parse_length_percent(ComponentValue const& value,
    LengthContext const& context, bool allow_auto, bool allow_percent)
{
    if (value.is_function()) {
        if (!is_math_function(value.function().name) && !is_anchor_function(value.function().name))
            return std::nullopt;
        CalcEvaluator evaluator({ &value }, context, allow_percent);
        std::optional<CalcValue> const result = evaluator.whole();
        if (!result || result->number)
            return std::nullopt;
        if (result->expression != 0)
            return LengthPercent::math(result->expression);
        // A percentage that comes to 0% is still one: calc(0% + 10px) is a
        // percentage of the containing block, auto where that is indefinite.
        if (result->percent == 0 && allow_percent && (t_anchor_functions & 4u) != 0 && holds_percentage(value))
            return LengthPercent { LengthPercent::Kind::Calc, result->px, 0 };
        return LengthPercent::calc(result->px, result->percent);
    }
    if (!value.is_token())
        return std::nullopt;
    Token const& token = value.token();
    if (token.type == Token::Type::Ident && allow_auto && ascii_ci_equals(token.value, "auto"))
        return LengthPercent::auto_value();
    if (token.type == Token::Type::Number) {
        // Only a 0 written as one: what calc() came to is a number.
        if (token.numeric_value == 0 && token.unit != calculated_number)
            return LengthPercent::px(0);
        return std::nullopt;
    }
    if (token.type == Token::Type::Percentage) {
        if (!allow_percent)
            return std::nullopt;
        return LengthPercent::percent_of(static_cast<float>(token.numeric_value));
    }
    if (token.type != Token::Type::Dimension)
        return std::nullopt;
    double const number = token.numeric_value;
    std::string_view const unit = token.unit;
    // The absolute units, anchored to 96 CSS px per inch, land in device
    // px through the context's scale; the relative ones are already there.
    double const scale = static_cast<double>(context.device_scale);
    if (ascii_ci_equals(unit, "px"))
        return LengthPercent::px(static_cast<float>(number * scale));
    if (ascii_ci_equals(unit, "em"))
        return LengthPercent::px(static_cast<float>(number * static_cast<double>(context.font_size)));
    if (ascii_ci_equals(unit, "rem"))
        return LengthPercent::px(static_cast<float>(number * static_cast<double>(context.root_font_size)));
    if (ascii_ci_equals(unit, "pt"))
        return LengthPercent::px(static_cast<float>(number * 4.0 / 3.0 * scale));
    if (ascii_ci_equals(unit, "in"))
        return LengthPercent::px(static_cast<float>(number * 96.0 * scale));
    if (ascii_ci_equals(unit, "cm"))
        return LengthPercent::px(static_cast<float>(number * 96.0 / 2.54 * scale));
    if (ascii_ci_equals(unit, "mm"))
        return LengthPercent::px(static_cast<float>(number * 96.0 / 25.4 * scale));
    if (ascii_ci_equals(unit, "q"))
        return LengthPercent::px(static_cast<float>(number * 96.0 / 101.6 * scale));
    if (ascii_ci_equals(unit, "pc"))
        return LengthPercent::px(static_cast<float>(number * 16.0 * scale));
    // The font-relative pair: `ex` is the face's x-height, `ch` the advance
    // of its "0".
    if (ascii_ci_equals(unit, "ex"))
        return LengthPercent::px(static_cast<float>(number * static_cast<double>(context.ex_size())));
    if (ascii_ci_equals(unit, "ch"))
        return LengthPercent::px(static_cast<float>(number * static_cast<double>(context.ch_size())));
    if (ascii_ci_equals(unit, "ic"))
        return LengthPercent::px(static_cast<float>(number * static_cast<double>(context.font_size)));
    if (ascii_ci_equals(unit, "lh") || ascii_ci_equals(unit, "rlh"))
        return LengthPercent::px(static_cast<float>(number * static_cast<double>(context.lh_size(unit.size() == 3))));
    // The viewport units, against the viewport this resolution is for. The
    // small, large and dynamic ones (css-values-4 §6.1.2: svh, lvh, dvh and
    // the rest) are the same lengths here: no interface of the window comes
    // and goes over the page. `vi` and `vb` are the viewport's size along
    // the root element's inline and block axes (css-values-4 §6.1.2.4).
    std::string_view viewport_unit = unit;
    if (viewport_unit.size() >= 3 && (viewport_unit[1] == 'v' || viewport_unit[1] == 'V')) {
        char const size = viewport_unit[0];
        if (size == 's' || size == 'S' || size == 'l' || size == 'L' || size == 'd' || size == 'D')
            viewport_unit.remove_prefix(1);
    }
    // The container query lengths: a query container's size along an axis.
    if (unit.size() >= 3 && (unit[0] == 'c' || unit[0] == 'C') && (unit[1] == 'q' || unit[1] == 'Q')) {
        std::string_view const which = unit.substr(2);
        char const code = ascii_ci_equals(which, "w") ? 'w'
            : ascii_ci_equals(which, "h")             ? 'h'
            : ascii_ci_equals(which, "i")             ? 'i'
            : ascii_ci_equals(which, "b")             ? 'b'
            : ascii_ci_equals(which, "min")           ? 'n'
            : ascii_ci_equals(which, "max")           ? 'x'
                                                      : '\0';
        if (code == '\0')
            return std::nullopt;
        if (context.container_length)
            return LengthPercent::px(static_cast<float>(number * static_cast<double>(context.container_length(context.container_source, code)) / 100.0));
        double const width = static_cast<double>(context.viewport_width);
        double const height = static_cast<double>(context.viewport_height);
        double const whole = code == 'w' || code == 'i' ? width
            : code == 'h' || code == 'b'               ? height
            : code == 'n'                              ? std::min(width, height)
                                                       : std::max(width, height);
        return LengthPercent::px(static_cast<float>(number * whole / 100.0));
    }
    bool const across = ascii_ci_equals(viewport_unit, "vw") || ascii_ci_equals(viewport_unit, context.root_vertical ? "vb" : "vi");
    bool const down = ascii_ci_equals(viewport_unit, "vh") || ascii_ci_equals(viewport_unit, context.root_vertical ? "vi" : "vb");
    bool const least = ascii_ci_equals(viewport_unit, "vmin");
    bool const most = ascii_ci_equals(viewport_unit, "vmax");
    if (!across && !down && !least && !most)
        return std::nullopt;
    if (context.used_viewport)
        *context.used_viewport |= across ? 1u : down ? 2u : 3u;
    double const viewport_width = static_cast<double>(context.viewport_width);
    double const viewport_height = static_cast<double>(context.viewport_height);
    double const whole = across ? viewport_width
        : down ? viewport_height
        : least ? std::min(viewport_width, viewport_height)
        : std::max(viewport_width, viewport_height);
    return LengthPercent::px(static_cast<float>(number * whole / 100.0));
}

// Writes the number each math function among the values comes to in its
// place, inside other functions too; whether there was any. One that comes
// to anything else is left for the property to read.
bool settle_numbers(std::vector<ComponentValue>& values, LengthContext const& context)
{
    bool settled = false;
    for (ComponentValue& value : values) {
        if (!value.is_function())
            continue;
        FunctionValue& call = std::get<FunctionValue>(value.value);
        // An easing function clamps what a calc() came to where it refuses
        // the number written: it reads its own.
        if (ascii_ci_equals(call.name, "steps") || ascii_ci_equals(call.name, "cubic-bezier") || ascii_ci_equals(call.name, "linear"))
            continue;
        if (!is_math_function(call.name)) {
            settled = settle_numbers(call.values, context) || settled;
            continue;
        }
        CalcEvaluator evaluator({ &value }, context, true);
        std::optional<CalcValue> const result = evaluator.whole();
        if (!result || !result->number)
            continue;
        Token number;
        number.type = Token::Type::Number;
        number.numeric_value = static_cast<double>(result->scalar);
        number.unit = calculated_number;
        number.numeric_type = number.numeric_value == std::floor(number.numeric_value) ? Token::NumericType::Integer : Token::NumericType::Number;
        value.value = std::move(number);
        settled = true;
    }
    return settled;
}

// The functions that stand for a token of their own, written in their place
// at any depth: the tree-counting ones (css-values-5 §9, `index` and `count`
// say the element's place among its siblings and how many they are), and
// ident(), the name its arguments spell joined together (§4.4). Whether
// there was any; one that is not well formed is left, for the property to
// refuse.
bool settle_token_functions(std::vector<ComponentValue>& values, LengthContext const& context,
    std::function<int(bool count)> const& place)
{
    bool settled = false;
    for (ComponentValue& value : values) {
        if (value.is_block()) {
            settled = settle_token_functions(std::get<SimpleBlock>(value.value).values, context, place) || settled;
            continue;
        }
        if (!value.is_function())
            continue;
        FunctionValue& call = std::get<FunctionValue>(value.value);
        settled = settle_token_functions(call.values, context, place) || settled;
        bool const index = ascii_ci_equals(call.name, "sibling-index");
        if (index || ascii_ci_equals(call.name, "sibling-count")) {
            if (!significant(call.values).empty())
                continue;
            Token number;
            number.type = Token::Type::Number;
            number.numeric_value = place(!index);
            number.unit = calculated_number;
            number.numeric_type = Token::NumericType::Integer;
            value.value = std::move(number);
            settled = true;
            continue;
        }
        if (!ascii_ci_equals(call.name, "ident"))
            continue;
        std::vector<ComponentValue> parts = call.values;
        settle_numbers(parts, context);
        std::string name;
        bool sound = true;
        for (ComponentValue const* const part : significant(parts)) {
            if (part->is_token(Token::Type::String) || part->is_token(Token::Type::Ident))
                name += part->token().value;
            else if (part->is_token(Token::Type::Number)
                && (part->token().numeric_type == Token::NumericType::Integer || part->token().unit == calculated_number))
                name += std::to_string(std::llround(part->token().numeric_value));
            else
                sound = false;
        }
        if (!sound || name.empty())
            continue;
        Token word;
        word.type = Token::Type::Ident;
        word.value = std::move(name);
        value.value = std::move(word);
        settled = true;
    }
    return settled;
}

// See the declaration: nullopt when there is nothing to work out, the
// function being read as it stands, and when what is there cannot be.
std::optional<ColorTerms> color_terms(FunctionValue const& function, Color current)
{
    bool const plain = std::any_of(std::begin(color_functions), std::end(color_functions),
        [&](std::string_view name) { return ascii_ci_equals(function.name, name); });
    if (!plain)
        return std::nullopt;
    std::vector<ComponentValue const*> const items = significant(function.values);
    bool const relative = items.size() > 2 && is_ident(items[0], "from");
    if (!relative && std::none_of(items.begin(), items.end(), [](ComponentValue const* item) { return item->is_function() && is_math_function(item->function().name); }))
        return std::nullopt;
    ColorTerms out;
    out.function.name = function.name;
    out.relative = relative;
    auto const number = [](double value) {
        Token token;
        token.type = Token::Type::Number;
        token.numeric_value = value;
        token.numeric_type = Token::NumericType::Number;
        return ComponentValue { token };
    };
    std::vector<std::pair<std::string_view, double>> keywords;
    std::size_t at = 0;
    if (relative) {
        std::optional<ColorF> const origin = parse_color_component_wide(*items[1], current);
        if (!origin)
            return std::nullopt;
        at = 2;
        std::string_view const space = items[2]->is_token(Token::Type::Ident) ? std::string_view(items[2]->token().value) : std::string_view();
        std::optional<ColorChannels> const channels = channels_of(function.name, space, *origin);
        if (!channels)
            return std::nullopt;
        for (std::size_t i = 0; i < 3; ++i)
            keywords.emplace_back(channels->names[i], channels->values[i]);
        keywords.emplace_back("alpha", origin->alpha);
        if (ascii_ci_equals(function.name, "color"))
            out.function.values.push_back(*items[at++]);
    }
    auto const put_in = [&](auto const& self, ComponentValue const& value) -> ComponentValue {
        if (value.is_token(Token::Type::Ident)) {
            for (auto const& [word, amount] : keywords) {
                if (ascii_ci_equals(value.token().value, word))
                    return number(amount);
            }
            return value;
        }
        ComponentValue copy = value;
        std::vector<ComponentValue>* const inside = value.is_function() ? &std::get<FunctionValue>(copy.value).values
            : value.is_block()                                          ? &std::get<SimpleBlock>(copy.value).values
                                                                        : nullptr;
        if (inside) {
            for (ComponentValue& item : *inside)
                item = self(self, item);
        }
        return copy;
    };
    LengthContext const context {};
    bool slash = false;
    for (; at < items.size(); ++at) {
        slash = slash || (items[at]->is_token(Token::Type::Delim) && items[at]->token().delim == U'/');
        ComponentValue item = relative ? put_in(put_in, *items[at]) : *items[at];
        if (!item.is_function() || !is_math_function(item.function().name)) {
            out.function.values.push_back(std::move(item));
            continue;
        }
        // A number, a percentage, or an angle.
        CalcEvaluator evaluator({ &item }, context, true);
        if (std::optional<CalcValue> const result = evaluator.whole(); result && result->expression == 0 && (result->number || result->px == 0)) {
            ComponentValue settled = number(static_cast<double>(result->number ? result->scalar : result->percent));
            if (!result->number)
                std::get<Token>(settled.value).type = Token::Type::Percentage;
            out.function.values.push_back(std::move(settled));
            continue;
        }
        CalcEvaluator angles({ &item }, context, false, true);
        std::optional<CalcValue> const angle = angles.whole();
        if (!angle || angle->number)
            return std::nullopt;
        ComponentValue settled = number(static_cast<double>(angle->px));
        std::get<Token>(settled.value).type = Token::Type::Dimension;
        std::get<Token>(settled.value).unit = "deg";
        out.function.values.push_back(std::move(settled));
    }
    // The alpha left out is the other color's.
    if (relative && !slash) {
        Token divide;
        divide.type = Token::Type::Delim;
        divide.delim = U'/';
        out.function.values.push_back(ComponentValue { divide });
        out.function.values.push_back(number(keywords.back().second));
    }
    return out;
}

std::optional<float> parse_border_width(ComponentValue const& value, LengthContext const& context)
{
    if (is_ident(&value, "thin"))
        return 1.0f * context.device_scale;
    if (is_ident(&value, "medium"))
        return 3.0f * context.device_scale;
    if (is_ident(&value, "thick"))
        return 5.0f * context.device_scale;
    auto length = parse_length_percent(value, context, false, false);
    if (length && length->kind == LengthPercent::Kind::Px && length->value >= 0)
        return length->value; // a negative width is no width at all: the declaration is ignored
    return std::nullopt;
}

std::optional<BorderStyle> parse_border_style(ComponentValue const& value)
{
    if (!value.is_token(Token::Type::Ident))
        return std::nullopt;
    std::string_view const name = value.token().value;
    if (ascii_ci_equals(name, "none"))
        return BorderStyle::None;
    if (ascii_ci_equals(name, "hidden"))
        return BorderStyle::Hidden;
    for (auto const& [word, style] : { std::pair { "solid", BorderStyle::Solid }, { "dotted", BorderStyle::Dotted },
             { "dashed", BorderStyle::Dashed }, { "double", BorderStyle::Double }, { "groove", BorderStyle::Groove },
             { "ridge", BorderStyle::Ridge }, { "inset", BorderStyle::Inset }, { "outset", BorderStyle::Outset } }) {
        if (ascii_ci_equals(name, word))
            return style;
    }
    return std::nullopt;
}

// --- Flow-relative properties -------------------------------------------------

// The physical properties a flow-relative one stands for (css-logical-1).
// `split` shares a shorthand's two values out, one to each edge; a
// shorthand that does not split gives all of them to both, which is what
// `border-inline: 1px solid` means.
struct LogicalMap {
    std::vector<std::string> names;
    bool split = true;
};

// Which physical edge a flow-relative name stands for: a question about
// the writing mode and the direction together. A horizontal mode runs its
// inline axis across the page and stacks lines down it; a vertical one
// runs the inline axis down and stacks lines sideways, from the right in
// `vertical-rl` and from the left in `vertical-lr`. `sideways-lr` is the
// one mode whose text reads upwards, so its start edge is the bottom.
std::optional<LogicalMap> logical_mapping(std::string_view name, bool rtl, WritingMode mode)
{
    bool const vertical = is_vertical(mode);
    bool const up = inline_runs_up(mode) != rtl;
    std::string const inline_start
        = vertical ? (up ? "bottom" : "top") : (rtl ? "right" : "left");
    std::string const inline_end
        = vertical ? (up ? "top" : "bottom") : (rtl ? "left" : "right");
    std::string const block_start
        = vertical ? (blocks_run_left(mode) ? "right" : "left") : "top";
    std::string const block_end
        = vertical ? (blocks_run_left(mode) ? "left" : "right") : "bottom";
    // margin-inline-start is margin-left where the content starts left.
    for (std::string_view const group : { "margin-", "padding-", "scroll-margin-", "scroll-padding-", "overflow-clip-margin-" }) {
        if (!name.starts_with(group))
            continue;
        std::string const prefix(group);
        std::string_view const rest = name.substr(group.size());
        if (rest == "inline-start")
            return LogicalMap { { prefix + inline_start } };
        if (rest == "inline-end")
            return LogicalMap { { prefix + inline_end } };
        if (rest == "block-start")
            return LogicalMap { { prefix + block_start } };
        if (rest == "block-end")
            return LogicalMap { { prefix + block_end } };
        if (rest == "inline")
            return LogicalMap { { prefix + inline_start, prefix + inline_end } };
        if (rest == "block")
            return LogicalMap { { prefix + block_start, prefix + block_end } };
        return std::nullopt;
    }
    // A corner by its two flow-relative sides, the block side first:
    // border-start-end-radius is where the block start meets the inline end.
    if (name.starts_with("border-") && name.ends_with("-radius") && name.size() > 14) {
        std::string_view const sides = name.substr(7, name.size() - 14);
        std::string const* block = nullptr;
        std::string const* in_line = nullptr;
        if (sides == "start-start" || sides == "start-end")
            block = &block_start;
        else if (sides == "end-start" || sides == "end-end")
            block = &block_end;
        if (block) {
            in_line = sides.ends_with("-start") ? &inline_start : &inline_end;
            std::string const& up_or_down = vertical ? *in_line : *block;
            std::string const& side = vertical ? *block : *in_line;
            return LogicalMap { { "border-" + up_or_down + "-" + side + "-radius" } };
        }
    }
    // The offsets a positioned box is placed by.
    if (name == "inset-inline-start")
        return LogicalMap { { inline_start } };
    if (name == "inset-inline-end")
        return LogicalMap { { inline_end } };
    if (name == "inset-block-start")
        return LogicalMap { { block_start } };
    if (name == "inset-block-end")
        return LogicalMap { { block_end } };
    if (name == "inset-inline")
        return LogicalMap { { inline_start, inline_end } };
    if (name == "inset-block")
        return LogicalMap { { block_start, block_end } };
    // border-inline-start[-width|-style|-color] and the axis shorthands:
    // border-inline-width takes one value per edge, border-inline one
    // whole border for both.
    if (name.starts_with("border-inline") || name.starts_with("border-block")) {
        bool const inline_axis = name.starts_with("border-inline");
        std::string_view rest = name.substr(inline_axis ? 13 : 12);
        std::string const start = "border-" + (inline_axis ? inline_start : block_start);
        std::string const end = "border-" + (inline_axis ? inline_end : block_end);
        if (rest.empty())
            return LogicalMap { { start, end }, false };
        if (rest == "-width" || rest == "-style" || rest == "-color")
            return LogicalMap { { start + std::string(rest), end + std::string(rest) } };
        bool const at_start = rest.starts_with("-start");
        if (!at_start && !rest.starts_with("-end"))
            return std::nullopt;
        std::string const edge = at_start ? start : end;
        rest = rest.substr(at_start ? 6 : 4);
        if (rest.empty())
            return LogicalMap { { edge } };
        if (rest == "-width" || rest == "-style" || rest == "-color")
            return LogicalMap { { edge + std::string(rest) } };
        return std::nullopt;
    }
    // The sizes: the inline size of a horizontal writing mode is its
    // width, of a vertical one its height.
    std::string const across = is_vertical(mode) ? "height" : "width";
    std::string const along = is_vertical(mode) ? "width" : "height";
    if (name == "inline-size")
        return LogicalMap { { across } };
    if (name == "block-size")
        return LogicalMap { { along } };
    if (name == "min-inline-size")
        return LogicalMap { { "min-" + across } };
    if (name == "min-block-size")
        return LogicalMap { { "min-" + along } };
    if (name == "max-inline-size")
        return LogicalMap { { "max-" + across } };
    if (name == "max-block-size")
        return LogicalMap { { "max-" + along } };
    if (name == "overflow-inline")
        return LogicalMap { { vertical ? "overflow-y" : "overflow-x" } };
    if (name == "overflow-block")
        return LogicalMap { { vertical ? "overflow-x" : "overflow-y" } };
    if (name == "overscroll-behavior-inline")
        return LogicalMap { { vertical ? "overscroll-behavior-y" : "overscroll-behavior-x" } };
    if (name == "overscroll-behavior-block")
        return LogicalMap { { vertical ? "overscroll-behavior-x" : "overscroll-behavior-y" } };
    if (name == "contain-intrinsic-inline-size")
        return LogicalMap { { "contain-intrinsic-" + across } };
    if (name == "contain-intrinsic-block-size")
        return LogicalMap { { "contain-intrinsic-" + along } };
    return std::nullopt;
}

// Whether display: contents on `element` does what it says, taking away
// the element's own box and keeping its children's (CSS Display 3,
// Appendix B). The HTML elements drawn as something other than their
// children, an svg laid out as a CSS box, the SVG elements whose children
// mean something else outside them, and every MathML element compute to
// none instead.
bool unboxes(dom::Element const& element)
{
    std::string const& ns = element.namespace_uri();
    if (ns == dom::ns::html) {
        static constexpr std::string_view replaced[] = { "br", "wbr", "meter", "progress", "canvas", "embed",
            "object", "audio", "iframe", "img", "video", "frame", "frameset", "input", "textarea", "select" };
        for (std::string_view const name : replaced) {
            if (element.local_name() == name)
                return false;
        }
        return true;
    }
    if (ns == dom::ns::svg) {
        // The renderable containers, the text content children and use
        // hoist their content; an svg does only inside SVG.
        dom::Node const* const parent = element.parent();
        bool const in_svg = parent && parent->is_element()
            && static_cast<dom::Element const*>(parent)->namespace_uri() == dom::ns::svg;
        if (element.local_name() == "svg")
            return in_svg;
        static constexpr std::string_view hoisting[] = { "a", "g", "switch", "tspan", "textPath", "use" };
        for (std::string_view const name : hoisting) {
            if (element.local_name() == name)
                return true;
        }
        return false;
    }
    if (ns == dom::ns::mathml)
        return false;
    return true;
}

// --- The resolver -------------------------------------------------------------

} // namespace

std::vector<ComponentValue> const* CustomProperties::find(std::string_view name) const
{
    auto const it = std::lower_bound(entries.begin(), entries.end(), name,
        [](Entry const& entry, std::string_view key) { return std::string_view(entry->name) < key; });
    if (it != entries.end() && (*it)->name == name)
        return (*it)->valid ? &(*it)->value : nullptr;
    return base ? base->find(name) : nullptr;
}

// The compiled side of a StyleSet: rules in cascade order and the index
// over them, built once per media context.
// --- Backgrounds ------------------------------------------------------------

using Values = std::vector<ComponentValue const*>;

// A declaration's values split at its top-level commas: one group per layer.
std::vector<Values> split_commas(Values const& values)
{
    std::vector<Values> groups(1);
    for (ComponentValue const* value : values) {
        if (value->is_token(Token::Type::Comma)) {
            groups.emplace_back();
            continue;
        }
        groups.back().push_back(value);
    }
    return groups;
}

// A shadow list (css-backgrounds-3 §7.1 for box-shadow, css-text-decor-4
// §7 for text-shadow): `none`, or shadows separated by commas, each a color,
// the lengths in one run (two offsets, a blur that is not negative, and for
// a box a spread) and for a box `inset`, in any order. Nullopt when the
// declaration is not one; an empty list for none.
std::optional<Shadows> parse_shadows(Values const& values, LengthContext const& context, Color current, bool box)
{
    if (values.size() == 1 && is_ident(values[0], "none"))
        return Shadows {};
    Shadows shadows;
    for (Values const& group : split_commas(values)) {
        Shadow shadow;
        bool color_seen = false;
        bool inset_seen = false;
        bool lengths_seen = false;
        std::size_t i = 0;
        while (i < group.size()) {
            ComponentValue const& value = *group[i];
            if (box && !inset_seen && is_ident(&value, "inset")) {
                inset_seen = true;
                shadow.inset = true;
                ++i;
                continue;
            }
            if (!lengths_seen) {
                std::vector<float> lengths;
                bool blur_calculated = false;
                while (i < group.size() && lengths.size() < (box ? 4u : 3u)) {
                    std::optional<LengthPercent> const length = parse_length_percent(*group[i], context, false, false);
                    // A calc() of lengths alone (em and px) is a length.
                    if (!length || !(length->kind == LengthPercent::Kind::Px || (length->kind == LengthPercent::Kind::Calc && length->percent == 0)))
                        break;
                    if (lengths.size() == 2)
                        blur_calculated = group[i]->is_function();
                    lengths.push_back(length->value);
                    ++i;
                }
                if (!lengths.empty()) {
                    // A negative blur written as such is no shadow; one a calc()
                    // comes to is held at zero (css-values-4 §10.12).
                    if (lengths.size() < 2 || (lengths.size() > 2 && lengths[2] < 0 && !blur_calculated))
                        return std::nullopt;
                    shadow.x = lengths[0];
                    shadow.y = lengths[1];
                    shadow.blur = lengths.size() > 2 ? std::max(0.0f, lengths[2]) : 0;
                    shadow.spread = lengths.size() > 3 ? lengths[3] : 0;
                    lengths_seen = true;
                    continue;
                }
            }
            if (!color_seen) {
                if (is_ident(&value, "currentcolor")) {
                    color_seen = true;
                    shadow.current_color = true;
                    shadow.color = current;
                    ++i;
                    continue;
                }
                if (std::optional<Color> const color = parse_color_component(value, current)) {
                    color_seen = true;
                    shadow.current_color = false;
                    shadow.color = *color;
                    ++i;
                    continue;
                }
            }
            return std::nullopt;
        }
        if (!lengths_seen)
            return std::nullopt;
        if (!color_seen)
            shadow.color = current; // a shadow with no color takes currentcolor
        shadows.push_back(shadow);
    }
    return shadows;
}

std::optional<float> parse_angle(ComponentValue const& value);
std::optional<std::string> url_of(ComponentValue const& value);
std::optional<BackgroundPosition> parse_background_position(Values const& values, std::size_t from,
    LengthContext const& context, std::size_t& taken, bool three_values = true);

// A <filter-value-list> (filter-effects-1 §11): `none`, or the filter
// functions and references to SVG filters in a row. Nullopt when the
// declaration is not one; an empty list for none. An amount left out is the function's default, and
// one past the function's range is clamped where the standard says so.
std::optional<FilterList> parse_filter_list(Values const& values, LengthContext const& context, Color current)
{
    if (values.size() == 1 && is_ident(values[0], "none"))
        return FilterList {};
    FilterList list;
    for (ComponentValue const* value : values) {
        FilterFunction function;
        using Kind = FilterFunction::Kind;
        if (std::optional<std::string> url = url_of(*value)) {
            function.kind = Kind::Reference;
            function.reference = std::move(*url);
            list.push_back(std::move(function));
            continue;
        }
        if (!value->is_function())
            return std::nullopt;
        std::string const name = lowercase_name(value->function().name);
        Values const arguments = significant(value->function().values);
        // <number> | <percentage>, never negative; the default when absent.
        auto const amount = [&](float missing, bool clamp_to_one) -> std::optional<float> {
            if (arguments.empty())
                return missing;
            if (arguments.size() != 1)
                return std::nullopt;
            Token const* const token = arguments[0]->is_token(Token::Type::Number) || arguments[0]->is_token(Token::Type::Percentage) ? &arguments[0]->token() : nullptr;
            if (token == nullptr)
                return std::nullopt;
            auto number = static_cast<float>(token->type == Token::Type::Percentage ? token->numeric_value / 100.0 : token->numeric_value);
            if (number < 0)
                return std::nullopt;
            return clamp_to_one ? std::min(number, 1.0f) : number;
        };
        std::optional<float> parsed;
        if (name == "blur") {
            function.kind = Kind::Blur;
            if (arguments.empty()) {
                parsed = 0.0f;
            } else if (arguments.size() == 1) {
                std::optional<LengthPercent> const length = parse_length_percent(*arguments[0], context, false, false);
                if (length && length->kind == LengthPercent::Kind::Px && length->value >= 0)
                    parsed = length->value;
            }
        } else if (name == "brightness") {
            function.kind = Kind::Brightness;
            parsed = amount(1, false);
        } else if (name == "contrast") {
            function.kind = Kind::Contrast;
            parsed = amount(1, false);
        } else if (name == "saturate") {
            function.kind = Kind::Saturate;
            parsed = amount(1, false);
        } else if (name == "grayscale") {
            function.kind = Kind::Grayscale;
            parsed = amount(1, true);
        } else if (name == "sepia") {
            function.kind = Kind::Sepia;
            parsed = amount(1, true);
        } else if (name == "invert") {
            function.kind = Kind::Invert;
            parsed = amount(1, true);
        } else if (name == "opacity") {
            function.kind = Kind::Opacity;
            parsed = amount(1, true);
        } else if (name == "hue-rotate") {
            function.kind = Kind::HueRotate;
            if (arguments.empty())
                parsed = 0.0f;
            else if (arguments.size() == 1)
                parsed = parse_angle(*arguments[0]);
        } else if (name == "drop-shadow") {
            // <color>? && <length>{2,3}: a text shadow's grammar, one of them.
            function.kind = Kind::DropShadow;
            bool const names_color = std::any_of(arguments.begin(), arguments.end(), [](ComponentValue const* argument) {
                return !argument->is_token(Token::Type::Dimension) && !argument->is_token(Token::Type::Number) && !(argument->is_function() && lowercase_name(argument->function().name) == "calc");
            });
            std::optional<Shadows> const shadows = parse_shadows(arguments, context, current, false);
            if (shadows && shadows->size() == 1) {
                Shadow const& shadow = shadows->front();
                function.x = shadow.x;
                function.y = shadow.y;
                function.color = shadow.color;
                function.current_color = !names_color;
                parsed = shadow.blur;
            }
        }
        if (!parsed)
            return std::nullopt;
        function.amount = *parsed;
        list.push_back(function);
    }
    if (list.empty())
        return std::nullopt;
    return list;
}

// An object-view-box's rectangle (css-images-5 §2): inset(), rect() or
// xywh(), with no corners to round.
std::optional<ObjectViewBox> parse_object_view_box(Values const& values, LengthContext const& context)
{
    if (values.size() != 1 || !values[0]->is_function())
        return std::nullopt;
    std::string const name = lowercase_name(values[0]->function().name);
    Values const arguments = significant(values[0]->function().values);
    ObjectViewBox box;
    std::vector<LengthPercent> given;
    std::vector<bool> automatic;
    for (ComponentValue const* argument : arguments) {
        if (name == "rect" && is_ident(argument, "auto")) {
            given.push_back(LengthPercent::px(0));
            automatic.push_back(true);
            continue;
        }
        std::optional<LengthPercent> const length = parse_length_percent(*argument, context, false, true);
        if (!length)
            return std::nullopt;
        given.push_back(*length);
        automatic.push_back(false);
    }
    if (name == "inset") {
        if (given.empty() || given.size() > 4)
            return std::nullopt;
        box.kind = ObjectViewBox::Kind::Inset;
        for (std::size_t side = 0; side < 4; ++side) {
            switch (given.size()) {
            case 1: box.values[side] = given[0]; break;
            case 2: box.values[side] = given[side % 2]; break;
            case 3: box.values[side] = side == 3 ? given[1] : given[side]; break;
            default: box.values[side] = given[side]; break;
            }
        }
        return box;
    }
    if ((name != "rect" && name != "xywh") || given.size() != 4)
        return std::nullopt;
    box.kind = name == "rect" ? ObjectViewBox::Kind::Rect : ObjectViewBox::Kind::Xywh;
    for (std::size_t i = 0; i < 4; ++i) {
        // A size is not below zero.
        if (name == "xywh" && i >= 2 && !arguments[i]->is_function() && (given[i].value < 0 || given[i].percent < 0))
            return std::nullopt;
        box.values[i] = given[i];
        box.automatic[i] = automatic[i];
    }
    return box;
}

// A clip-path (css-masking-1 §5.1): `none`, or a basic shape of css-shapes-1
// §3 with or without the box it is sized against, or that box alone.
// Nullopt when the declaration is not one — a reference to an SVG clipPath
// element among them, which nothing here draws; a null pointer for none.
std::optional<std::shared_ptr<ClipPath const>> parse_clip_path(Values const& values, LengthContext const& context,
    ClipPath::Box usual = ClipPath::Box::Border)
{
    if (values.size() == 1 && is_ident(values[0], "none"))
        return std::shared_ptr<ClipPath const> {};
    ClipPath clip;
    clip.box = usual;
    bool shape_seen = false;
    bool box_seen = false;
    auto const length = [&](ComponentValue const& value) -> std::optional<LengthPercent> {
        return parse_length_percent(value, context, false, true);
    };
    auto const fill_rule = [&](Values const& arguments, std::size_t& at) {
        // [ <fill-rule> , ]? at the head of a polygon or a path.
        if (at + 1 < arguments.size() && arguments[at]->is_token(Token::Type::Ident) && arguments[at + 1]->is_token(Token::Type::Comma)
            && (is_ident(arguments[at], "nonzero") || is_ident(arguments[at], "evenodd"))) {
            clip.even_odd = is_ident(arguments[at], "evenodd");
            at += 2;
        }
    };
    // `at <position>` closing a circle or an ellipse.
    auto const center = [&](Values const& arguments, std::size_t at) {
        if (at == arguments.size())
            return true;
        if (!is_ident(arguments[at], "at"))
            return false;
        std::size_t taken = 0;
        std::optional<BackgroundPosition> const position = parse_background_position(arguments, at + 1, context, taken);
        // A basic shape's <position> has no three-value form (css-values-4 §9.1).
        if (!position || at + 1 + taken != arguments.size() || taken == 3)
            return false;
        clip.center_x = position->x;
        clip.center_y = position->y;
        clip.center_given = true;
        return true;
    };
    auto const radius = [&](ComponentValue const& value) -> std::optional<ClipPath::Radius> {
        if (is_ident(&value, "closest-side"))
            return ClipPath::Radius { ClipPath::Radius::Kind::ClosestSide, LengthPercent::px(0) };
        if (is_ident(&value, "farthest-side"))
            return ClipPath::Radius { ClipPath::Radius::Kind::FarthestSide, LengthPercent::px(0) };
        std::optional<LengthPercent> const given = length(value);
        if (!given || (!value.is_function() && (given->value < 0 || given->percent < 0)))
            return std::nullopt;
        return ClipPath::Radius { ClipPath::Radius::Kind::Length, *given };
    };
    for (ComponentValue const* value : values) {
        if (value->is_token(Token::Type::Ident)) {
            static constexpr std::pair<std::string_view, ClipPath::Box> boxes[] = { { "border-box", ClipPath::Box::Border },
                { "padding-box", ClipPath::Box::Padding }, { "content-box", ClipPath::Box::Content }, { "margin-box", ClipPath::Box::Margin },
                { "fill-box", ClipPath::Box::Content }, { "stroke-box", ClipPath::Box::Border }, { "view-box", ClipPath::Box::Border } };
            bool found = false;
            for (auto const& [word, box] : boxes) {
                if (!box_seen && is_ident(value, word)) {
                    clip.box = box;
                    found = box_seen = true;
                }
            }
            if (!found)
                return std::nullopt;
            continue;
        }
        if (!value->is_function() || shape_seen)
            return std::nullopt;
        shape_seen = true;
        std::string const name = lowercase_name(value->function().name);
        Values const arguments = significant(value->function().values);
        if (name == "inset" || name == "rect" || name == "xywh") {
            // inset( <length-percentage>{1,4} [ round <'border-radius'> ]? ), and
            // its two other spellings: rect() names each edge from the box's top
            // and left (auto = that side's own edge), xywh() a corner and a size.
            clip.shape = ClipPath::Shape::Inset;
            std::vector<LengthPercent> offsets;
            std::vector<bool> automatic;
            std::size_t at = 0;
            for (; at < arguments.size() && !is_ident(arguments[at], "round"); ++at) {
                if (name == "rect" && is_ident(arguments[at], "auto")) {
                    offsets.push_back(LengthPercent::px(0));
                    automatic.push_back(true);
                    continue;
                }
                std::optional<LengthPercent> const offset = length(*arguments[at]);
                if (!offset)
                    return std::nullopt;
                offsets.push_back(*offset);
                automatic.push_back(false);
            }
            auto const from_far_edge = [](LengthPercent const& from_near) {
                // 100% minus the distance from the near edge.
                float const px = from_near.kind == LengthPercent::Kind::Percent ? 0 : from_near.value;
                float const percent = from_near.kind == LengthPercent::Kind::Percent ? from_near.value : from_near.kind == LengthPercent::Kind::Calc ? from_near.percent : 0;
                return LengthPercent::calc(-px, 100 - percent);
            };
            auto const sum = [](LengthPercent const& a, LengthPercent const& b) {
                auto const px = [](LengthPercent const& v) { return v.kind == LengthPercent::Kind::Percent ? 0 : v.value; };
                auto const percent = [](LengthPercent const& v) { return v.kind == LengthPercent::Kind::Percent ? v.value : v.kind == LengthPercent::Kind::Calc ? v.percent : 0; };
                return LengthPercent::calc(px(a) + px(b), percent(a) + percent(b));
            };
            if (name == "inset") {
                if (offsets.empty() || offsets.size() > 4)
                    return std::nullopt;
                for (std::size_t side = 0; side < 4; ++side) {
                    // One value covers every side, two top/bottom and
                    // left/right, three leave the left to match the right.
                    switch (offsets.size()) {
                    case 1: clip.inset[side] = offsets[0]; break;
                    case 2: clip.inset[side] = offsets[side % 2]; break;
                    case 3: clip.inset[side] = side == 3 ? offsets[1] : offsets[side]; break;
                    default: clip.inset[side] = offsets[side]; break;
                    }
                }
            } else if (name == "rect") {
                // top, right, bottom, left — each from the top or the left edge.
                if (offsets.size() != 4)
                    return std::nullopt;
                clip.inset[0] = offsets[0];
                clip.inset[1] = automatic[1] ? LengthPercent::px(0) : from_far_edge(offsets[1]);
                clip.inset[2] = automatic[2] ? LengthPercent::px(0) : from_far_edge(offsets[2]);
                clip.inset[3] = offsets[3];
            } else {
                // x, y, width, height, the size not below zero.
                if (offsets.size() != 4)
                    return std::nullopt;
                for (std::size_t i = 2; i < 4; ++i) {
                    if (!arguments[i]->is_function() && (offsets[i].value < 0 || offsets[i].percent < 0))
                        return std::nullopt;
                }
                clip.inset[0] = offsets[1];
                clip.inset[3] = offsets[0];
                clip.inset[1] = from_far_edge(sum(offsets[0], offsets[2]));
                clip.inset[2] = from_far_edge(sum(offsets[1], offsets[3]));
            }
            if (at < arguments.size()) {
                // round <'border-radius'>: up to four lengths, a slash, up to four more.
                std::vector<LengthPercent> across;
                std::vector<LengthPercent> down;
                bool past_slash = false;
                for (++at; at < arguments.size(); ++at) {
                    if (arguments[at]->is_token(Token::Type::Delim) && arguments[at]->token().delim == U'/') {
                        if (past_slash)
                            return std::nullopt;
                        past_slash = true;
                        continue;
                    }
                    std::optional<LengthPercent> const corner = length(*arguments[at]);
                    if (!corner || (!arguments[at]->is_function() && (corner->value < 0 || corner->percent < 0)))
                        return std::nullopt;
                    (past_slash ? down : across).push_back(*corner);
                }
                if (across.empty() || across.size() > 4 || down.size() > 4 || (past_slash && down.empty()))
                    return std::nullopt;
                if (!past_slash)
                    down = across;
                auto const corner = [](std::vector<LengthPercent> const& list, std::size_t which) {
                    switch (list.size()) {
                    case 1: return list[0];
                    case 2: return list[which % 2];
                    case 3: return which == 3 ? list[1] : list[which];
                    default: return list[which];
                    }
                };
                for (std::size_t which = 0; which < 4; ++which) {
                    clip.radii[which * 2] = corner(across, which);
                    clip.radii[which * 2 + 1] = corner(down, which);
                }
            }
        } else if (name == "circle") {
            // circle( <radius>? [ at <position> ]? )
            clip.shape = ClipPath::Shape::Circle;
            std::size_t at = 0;
            if (at < arguments.size() && !is_ident(arguments[at], "at")) {
                std::optional<ClipPath::Radius> const given = radius(*arguments[at]);
                if (!given)
                    return std::nullopt;
                clip.radius_x = clip.radius_y = *given;
                ++at;
            }
            if (!center(arguments, at))
                return std::nullopt;
        } else if (name == "ellipse") {
            // ellipse( [ <radius>{2} ]? [ at <position> ]? )
            clip.shape = ClipPath::Shape::Ellipse;
            std::size_t at = 0;
            if (at < arguments.size() && !is_ident(arguments[at], "at")) {
                if (at + 1 >= arguments.size())
                    return std::nullopt;
                std::optional<ClipPath::Radius> const across = radius(*arguments[at]);
                std::optional<ClipPath::Radius> const down = radius(*arguments[at + 1]);
                if (!across || !down)
                    return std::nullopt;
                clip.radius_x = *across;
                clip.radius_y = *down;
                at += 2;
            }
            if (!center(arguments, at))
                return std::nullopt;
        } else if (name == "polygon") {
            // polygon( [ <fill-rule> , ]? [ <length-percentage> <length-percentage> ]# )
            clip.shape = ClipPath::Shape::Polygon;
            std::size_t at = 0;
            fill_rule(arguments, at);
            while (at < arguments.size()) {
                if (at + 1 >= arguments.size())
                    return std::nullopt;
                std::optional<LengthPercent> const x = length(*arguments[at]);
                std::optional<LengthPercent> const y = length(*arguments[at + 1]);
                if (!x || !y)
                    return std::nullopt;
                clip.points.emplace_back(*x, *y);
                at += 2;
                if (at < arguments.size()) {
                    if (!arguments[at]->is_token(Token::Type::Comma) || at + 1 == arguments.size())
                        return std::nullopt;
                    ++at;
                }
            }
            if (clip.points.empty())
                return std::nullopt;
        } else if (name == "shape") {
            // shape( <fill-rule>? from <position> , <shape-command># ) (css-shapes-2 §3.2)
            clip.shape = ClipPath::Shape::Commands;
            using Command = ClipPath::Command;
            std::vector<Values> parts(1);
            for (ComponentValue const* argument : arguments) {
                if (argument->is_token(Token::Type::Comma))
                    parts.emplace_back();
                else
                    parts.back().push_back(argument);
            }
            // A coordinate of one axis: a length, a percentage, or an edge's name.
            auto const along = [&](ComponentValue const& coordinate, bool across) -> std::optional<LengthPercent> {
                for (auto const& [word, percent] : { std::pair { across ? "left" : "top", 0.0f }, std::pair { "center", 50.0f },
                         std::pair { across ? "right" : "bottom", 100.0f }, std::pair { across ? "x-start" : "y-start", 0.0f },
                         std::pair { across ? "x-end" : "y-end", 100.0f } }) {
                    if (is_ident(&coordinate, word))
                        return LengthPercent::percent_of(percent);
                }
                return length(coordinate);
            };
            // A pair from `at`: two coordinates, or (where `position`) one
            // or two edge names in either order. How many values it took.
            auto const pair = [&](Values const& words, std::size_t at, bool position, LengthPercent& x, LengthPercent& y) -> std::size_t {
                if (at >= words.size())
                    return 0;
                auto const vertical_word = [&](ComponentValue const* w) { return is_ident(w, "top") || is_ident(w, "bottom") || is_ident(w, "y-start") || is_ident(w, "y-end"); };
                auto const horizontal_word = [&](ComponentValue const* w) { return is_ident(w, "left") || is_ident(w, "right") || is_ident(w, "x-start") || is_ident(w, "x-end"); };
                bool const second = at + 1 < words.size() && !is_ident(words[at + 1], "with") && !is_ident(words[at + 1], "of")
                    && !is_ident(words[at + 1], "from") && !(words[at + 1]->is_token(Token::Type::Delim) && words[at + 1]->token().delim == U'/');
                if (!position && (!second || words[at]->is_token(Token::Type::Ident) || words[at + 1]->is_token(Token::Type::Ident)))
                    return 0;
                if (!second) {
                    // One value: an edge, the other axis centered.
                    if (vertical_word(words[at])) {
                        x = LengthPercent::percent_of(50);
                        std::optional<LengthPercent> const v = along(*words[at], false);
                        if (!v)
                            return 0;
                        y = *v;
                        return 1;
                    }
                    std::optional<LengthPercent> const h = along(*words[at], true);
                    if (!h)
                        return 0;
                    x = *h;
                    y = LengthPercent::percent_of(50);
                    return 1;
                }
                bool const swapped = vertical_word(words[at]) || horizontal_word(words[at + 1]);
                std::optional<LengthPercent> const h = along(*words[swapped ? at + 1 : at], true);
                std::optional<LengthPercent> const v = along(*words[swapped ? at : at + 1], false);
                if (!h || !v)
                    return 0;
                x = *h;
                y = *v;
                return 2;
            };
            {
                Values const& first = parts[0];
                std::size_t at = 0;
                if (at < first.size() && (is_ident(first[at], "nonzero") || is_ident(first[at], "evenodd"))) {
                    clip.even_odd = is_ident(first[at], "evenodd");
                    ++at;
                }
                if (at >= first.size() || !is_ident(first[at], "from"))
                    return std::nullopt;
                std::size_t const taken = pair(first, at + 1, true, clip.from_x, clip.from_y);
                if (taken == 0 || at + 1 + taken != first.size())
                    return std::nullopt;
            }
            if (parts.size() < 2)
                return std::nullopt;
            for (std::size_t i = 1; i < parts.size(); ++i) {
                Values const& words = parts[i];
                if (words.empty())
                    return std::nullopt;
                Command command;
                if (is_ident(words[0], "close")) {
                    if (words.size() != 1)
                        return std::nullopt;
                    command.verb = Command::Verb::Close;
                    clip.commands.push_back(command);
                    continue;
                }
                static constexpr std::pair<std::string_view, Command::Verb> verbs[] = { { "move", Command::Verb::Move }, { "line", Command::Verb::Line },
                    { "hline", Command::Verb::HLine }, { "vline", Command::Verb::VLine }, { "curve", Command::Verb::Curve },
                    { "smooth", Command::Verb::Smooth }, { "arc", Command::Verb::Arc } };
                auto const verb = std::find_if(std::begin(verbs), std::end(verbs), [&](auto const& entry) { return is_ident(words[0], entry.first); });
                if (verb == std::end(verbs) || words.size() < 3 || !(is_ident(words[1], "to") || is_ident(words[1], "by")))
                    return std::nullopt;
                command.verb = verb->second;
                command.by = is_ident(words[1], "by");
                std::size_t at = 2;
                if (command.verb == Command::Verb::HLine || command.verb == Command::Verb::VLine) {
                    bool const across = command.verb == Command::Verb::HLine;
                    std::optional<LengthPercent> const where = command.by && words[at]->is_token(Token::Type::Ident) ? std::nullopt : along(*words[at], across);
                    if (!where || words.size() != 3)
                        return std::nullopt;
                    (across ? command.x : command.y) = *where;
                    clip.commands.push_back(command);
                    continue;
                }
                std::size_t const taken = pair(words, at, !command.by, command.x, command.y);
                if (taken == 0)
                    return std::nullopt;
                at += taken;
                auto const control = [&](std::size_t which) {
                    std::size_t const got = pair(words, at, !command.by, command.control_x[which], command.control_y[which]);
                    if (got == 0)
                        return false;
                    at += got;
                    if (at < words.size() && is_ident(words[at], "from")) {
                        if (got != 2 || at + 1 >= words.size())
                            return false;
                        if (is_ident(words[at + 1], "start"))
                            command.control_from[which] = Command::From::Start;
                        else if (is_ident(words[at + 1], "end"))
                            command.control_from[which] = Command::From::End;
                        else if (is_ident(words[at + 1], "origin"))
                            command.control_from[which] = Command::From::Origin;
                        else
                            return false;
                        at += 2;
                    }
                    command.controls = static_cast<std::uint8_t>(which + 1);
                    return true;
                };
                if (command.verb == Command::Verb::Curve || command.verb == Command::Verb::Smooth) {
                    bool const with = at < words.size() && is_ident(words[at], "with");
                    if (command.verb == Command::Verb::Curve && !with)
                        return std::nullopt;
                    if (with) {
                        ++at;
                        if (!control(0))
                            return std::nullopt;
                        if (command.verb == Command::Verb::Curve && at < words.size() && words[at]->is_token(Token::Type::Delim)
                            && words[at]->token().delim == U'/') {
                            ++at;
                            if (!control(1))
                                return std::nullopt;
                        }
                    }
                } else if (command.verb == Command::Verb::Arc) {
                    if (at >= words.size() || !is_ident(words[at], "of") || at + 1 >= words.size())
                        return std::nullopt;
                    ++at;
                    std::optional<LengthPercent> const first = length(*words[at]);
                    if (!first)
                        return std::nullopt;
                    command.radius_x = command.radius_y = *first;
                    ++at;
                    if (at < words.size() && !words[at]->is_token(Token::Type::Ident)) {
                        std::optional<LengthPercent> const second = length(*words[at]);
                        if (!second)
                            return std::nullopt;
                        command.radius_y = *second;
                        command.two_radii = true;
                        ++at;
                    }
                    bool sweep = false;
                    bool size = false;
                    bool turned = false;
                    while (at < words.size()) {
                        if (!sweep && (is_ident(words[at], "cw") || is_ident(words[at], "ccw"))) {
                            command.clockwise = is_ident(words[at], "cw");
                            sweep = true;
                            ++at;
                        } else if (!size && (is_ident(words[at], "large") || is_ident(words[at], "small"))) {
                            command.large = is_ident(words[at], "large");
                            size = true;
                            ++at;
                        } else if (!turned && is_ident(words[at], "rotate") && at + 1 < words.size()) {
                            std::optional<float> const degrees = parse_angle(*words[at + 1]);
                            if (!degrees)
                                return std::nullopt;
                            command.rotate = *degrees;
                            turned = true;
                            at += 2;
                        } else {
                            return std::nullopt;
                        }
                    }
                }
                if (at != words.size())
                    return std::nullopt;
                clip.commands.push_back(command);
            }
        } else if (name == "path") {
            // path( [ <fill-rule> , ]? <string> )
            clip.shape = ClipPath::Shape::Path;
            std::size_t at = 0;
            fill_rule(arguments, at);
            if (at + 1 != arguments.size() || !arguments[at]->is_token(Token::Type::String) || !svg::path_data_valid(arguments[at]->token().value))
                return std::nullopt;
            clip.path = arguments[at]->token().value;
            clip.path_scale = context.device_scale;
        } else {
            return std::nullopt;
        }
    }
    if (!shape_seen && !box_seen)
        return std::nullopt;
    return std::make_shared<ClipPath const>(std::move(clip));
}

bool all_none(std::vector<BackgroundImage> const& images)
{
    for (BackgroundImage const& image : images) {
        // (An image-set() none of whose options is shown is still said back.)
        if (!image.none() || image.set)
            return false;
    }
    return true;
}

// url(x) as a token, or url("x") as a function: the text as written.
std::optional<std::string> url_of(ComponentValue const& value)
{
    if (value.is_token(Token::Type::Url))
        return value.token().value;
    if (value.is_function() && ascii_ci_equals(value.function().name, "url")) {
        for (ComponentValue const& inner : value.function().values) {
            if (inner.is_token(Token::Type::Whitespace))
                continue;
            if (inner.is_token(Token::Type::String))
                return inner.token().value;
            return std::nullopt;
        }
    }
    return std::nullopt;
}

// An <angle> in degrees: deg, grad, rad or turn (a bare 0 counts).
// An angle in degrees: one token, or a calculation over angles.
std::optional<float> parse_angle(ComponentValue const& value)
{
    if (!value.is_function())
        return angle_token(value);
    if (!is_math_function(value.function().name))
        return std::nullopt;
    LengthContext const context {};
    CalcEvaluator evaluator({ &value }, context, false, true);
    std::optional<CalcValue> const result = evaluator.whole();
    if (!result || result->number)
        return std::nullopt;
    return std::isnan(result->px) ? 0.0f : result->px;
}

// --- Transforms (css-transforms-1, css-transforms-2) ----------------------------

TransformLength transform_length(LengthPercent const& length)
{
    switch (length.kind) {
    case LengthPercent::Kind::Percent: return { 0, static_cast<double>(length.value) };
    case LengthPercent::Kind::Calc: return { static_cast<double>(length.value), static_cast<double>(length.percent) };
    case LengthPercent::Kind::Math: return { 0, 0, length.expression };
    default: return { static_cast<double>(length.value), 0 };
    }
}

// white-space is css-text-4's shorthand of text-wrap-mode and
// white-space-collapse; a style keeps the pair as the one keyword. pre-line
// without wrapping has no keyword, and stays as it is.
bool wraps(WhiteSpace mode) { return mode != WhiteSpace::NoWrap && mode != WhiteSpace::Pre; }
WhiteSpace with_wrap(WhiteSpace mode, bool wrap)
{
    if (wrap)
        return mode == WhiteSpace::NoWrap ? WhiteSpace::Normal : mode == WhiteSpace::Pre ? WhiteSpace::PreWrap : mode;
    return mode == WhiteSpace::Normal ? WhiteSpace::NoWrap
        : mode == WhiteSpace::PreWrap || mode == WhiteSpace::BreakSpaces ? WhiteSpace::Pre
                                                                         : mode;
}

template<typename Copy>
void copy_border_image(ComputedStyle& to, ComputedStyle const& from, Copy const& copy)
{
    BorderImage const initial;
    BorderImage whole = to.border_image ? *to.border_image : initial;
    copy(whole, from.border_image ? *from.border_image : initial);
    to.border_image = std::make_shared<BorderImage const>(std::move(whole));
}

// One part of a style's transform taken from another style: what
// `inherit` and the initial value copy.
template<auto Member>
void copy_transform_part(ComputedStyle& to, ComputedStyle const& from)
{
    Transforms const initial;
    Transforms const& source = from.transforms ? *from.transforms : initial;
    edit_transforms(to, [&](Transforms& t) { t.*Member = source.*Member; });
}

// One list of a style's mask layers taken from another style, as above.
template<auto Member>
void copy_mask_list(ComputedStyle& to, ComputedStyle const& from)
{
    Masks const initial;
    Masks const& source = from.mask ? *from.mask : initial;
    auto layers = std::make_shared<Masks>(to.mask ? *to.mask : initial);
    (*layers).*Member = source.*Member;
    to.mask = std::move(layers);
}

// A function's arguments, one value between each two commas; nullopt when
// a place is empty or holds more than one value.
std::optional<Values> comma_arguments(FunctionValue const& call)
{
    Values out;
    bool wants_value = true;
    for (ComponentValue const* item : significant(call.values)) {
        if (item->is_token(Token::Type::Comma)) {
            if (wants_value)
                return std::nullopt;
            wants_value = true;
        } else {
            if (!wants_value)
                return std::nullopt;
            out.push_back(item);
            wants_value = false;
        }
    }
    if (wants_value)
        return std::nullopt;
    return out;
}

// <transform-function>+ (css-transforms-1 §10, css-transforms-2 §12).
std::optional<TransformList> parse_transform_list(Values const& values, LengthContext const& context)
{
    using Kind = TransformFunction::Kind;
    TransformList list;
    for (ComponentValue const* value : values) {
        if (!value->is_function())
            return std::nullopt;
        std::string const name = lowercase_name(value->function().name);
        std::optional<Values> const arguments = comma_arguments(value->function());
        if (!arguments)
            return std::nullopt;
        Values const& a = *arguments;
        TransformFunction f;
        f.n[15] = static_cast<double>(a.size());
        auto const length = [&](std::size_t i, bool percent) -> std::optional<TransformLength> {
            std::optional<LengthPercent> const parsed = parse_length_percent(*a[i], context, false, percent);
            if (!parsed)
                return std::nullopt;
            return transform_length(*parsed);
        };
        auto const number = [&](std::size_t i) { return parse_number_value(*a[i]); };
        auto const factor = [&](std::size_t i) -> std::optional<double> {
            if (std::optional<double> const plain = parse_number_value(*a[i]))
                return plain;
            if (std::optional<double> const percent = parse_percentage_value(*a[i]))
                return *percent / 100.0;
            return std::nullopt;
        };
        auto const angle = [&](std::size_t i) -> std::optional<double> {
            std::optional<float> const degrees = parse_angle(*a[i]);
            if (!degrees)
                return std::nullopt;
            return static_cast<double>(*degrees);
        };
        if (name == "matrix" || name == "matrix3d") {
            std::size_t const count = name == "matrix" ? 6 : 16;
            if (a.size() != count)
                return std::nullopt;
            f.kind = name == "matrix" ? Kind::Matrix : Kind::Matrix3d;
            for (std::size_t i = 0; i < count; ++i) {
                std::optional<double> const entry = number(i);
                if (!entry)
                    return std::nullopt;
                f.n[i] = *entry;
            }
        } else if (name == "translate") {
            if (a.empty() || a.size() > 2)
                return std::nullopt;
            f.kind = Kind::Translate;
            std::optional<TransformLength> const x = length(0, true);
            std::optional<TransformLength> const y = a.size() > 1 ? length(1, true) : TransformLength {};
            if (!x || !y)
                return std::nullopt;
            f.x = *x;
            f.y = *y;
        } else if (name == "translatex" || name == "translatey") {
            if (a.size() != 1)
                return std::nullopt;
            std::optional<TransformLength> const amount = length(0, true);
            if (!amount)
                return std::nullopt;
            f.kind = name == "translatex" ? Kind::TranslateX : Kind::TranslateY;
            (name == "translatex" ? f.x : f.y) = *amount;
        } else if (name == "translatez") {
            if (a.size() != 1)
                return std::nullopt;
            std::optional<TransformLength> const z = length(0, false);
            if (!z)
                return std::nullopt;
            f.kind = Kind::TranslateZ;
            f.n[0] = z->px;
        } else if (name == "translate3d") {
            if (a.size() != 3)
                return std::nullopt;
            std::optional<TransformLength> const x = length(0, true);
            std::optional<TransformLength> const y = length(1, true);
            std::optional<TransformLength> const z = length(2, false);
            if (!x || !y || !z)
                return std::nullopt;
            f.kind = Kind::Translate3d;
            f.x = *x;
            f.y = *y;
            f.n[0] = z->px;
        } else if (name == "scale") {
            if (a.empty() || a.size() > 2)
                return std::nullopt;
            std::optional<double> const x = factor(0);
            std::optional<double> const y = a.size() > 1 ? factor(1) : x;
            if (!x || !y)
                return std::nullopt;
            f.kind = Kind::Scale;
            f.n[0] = *x;
            f.n[1] = *y;
            f.n[2] = 1;
        } else if (name == "scalex" || name == "scaley" || name == "scalez") {
            if (a.size() != 1)
                return std::nullopt;
            std::optional<double> const amount = factor(0);
            if (!amount)
                return std::nullopt;
            f.kind = name == "scalex" ? Kind::ScaleX : name == "scaley" ? Kind::ScaleY : Kind::ScaleZ;
            f.n[0] = f.n[1] = f.n[2] = 1;
            f.n[name == "scalex" ? 0 : name == "scaley" ? 1 : 2] = *amount;
        } else if (name == "scale3d") {
            if (a.size() != 3)
                return std::nullopt;
            f.kind = Kind::Scale3d;
            for (std::size_t i = 0; i < 3; ++i) {
                std::optional<double> const amount = factor(i);
                if (!amount)
                    return std::nullopt;
                f.n[i] = *amount;
            }
        } else if (name == "rotate" || name == "rotatex" || name == "rotatey" || name == "rotatez") {
            if (a.size() != 1)
                return std::nullopt;
            std::optional<double> const turned = angle(0);
            if (!turned)
                return std::nullopt;
            f.kind = name == "rotate" ? Kind::Rotate : name == "rotatex" ? Kind::RotateX : name == "rotatey" ? Kind::RotateY : Kind::RotateZ;
            f.n[3] = *turned;
        } else if (name == "rotate3d") {
            if (a.size() != 4)
                return std::nullopt;
            f.kind = Kind::Rotate3d;
            for (std::size_t i = 0; i < 3; ++i) {
                std::optional<double> const part = number(i);
                if (!part)
                    return std::nullopt;
                f.n[i] = *part;
            }
            std::optional<double> const turned = angle(3);
            if (!turned)
                return std::nullopt;
            f.n[3] = *turned;
        } else if (name == "skew") {
            if (a.empty() || a.size() > 2)
                return std::nullopt;
            std::optional<double> const x = angle(0);
            std::optional<double> const y = a.size() > 1 ? angle(1) : 0.0;
            if (!x || !y)
                return std::nullopt;
            f.kind = Kind::Skew;
            f.n[0] = *x;
            f.n[1] = *y;
        } else if (name == "skewx" || name == "skewy") {
            if (a.size() != 1)
                return std::nullopt;
            std::optional<double> const leaned = angle(0);
            if (!leaned)
                return std::nullopt;
            f.kind = name == "skewx" ? Kind::SkewX : Kind::SkewY;
            f.n[name == "skewx" ? 0 : 1] = *leaned;
        } else if (name == "perspective") {
            if (a.size() != 1)
                return std::nullopt;
            f.kind = Kind::Perspective;
            if (is_ident(a[0], "none")) {
                f.n[0] = -1;
            } else {
                std::optional<TransformLength> const depth = length(0, false);
                if (!depth || depth->px < 0)
                    return std::nullopt;
                f.n[0] = depth->px;
            }
        } else {
            return std::nullopt;
        }
        list.functions.push_back(std::move(f));
    }
    if (list.functions.empty())
        return std::nullopt;
    return list;
}

// transform-origin's and perspective-origin's two places (css-transforms-1
// §6): a keyword or a length on each axis, the keywords in either order.
bool parse_origin_pair(Values const& values, LengthContext const& context, TransformLength& x, TransformLength& y)
{
    enum class Word : std::uint8_t { Horizontal, Vertical, Center, Length };
    struct Place {
        Word word = Word::Length;
        TransformLength length;
    };
    auto const read = [&](ComponentValue const& value) -> std::optional<Place> {
        if (value.is_token(Token::Type::Ident)) {
            std::string_view const word = value.token().value;
            if (ascii_ci_equals(word, "left"))
                return Place { Word::Horizontal, { 0, 0 } };
            if (ascii_ci_equals(word, "right"))
                return Place { Word::Horizontal, { 0, 100 } };
            if (ascii_ci_equals(word, "top"))
                return Place { Word::Vertical, { 0, 0 } };
            if (ascii_ci_equals(word, "bottom"))
                return Place { Word::Vertical, { 0, 100 } };
            if (ascii_ci_equals(word, "center"))
                return Place { Word::Center, { 0, 50 } };
            return std::nullopt;
        }
        std::optional<LengthPercent> const parsed = parse_length_percent(value, context, false);
        if (!parsed)
            return std::nullopt;
        return Place { Word::Length, transform_length(*parsed) };
    };
    if (values.empty() || values.size() > 2)
        return false;
    std::optional<Place> const first = read(*values[0]);
    if (!first)
        return false;
    if (values.size() == 1) {
        x = first->word == Word::Vertical ? TransformLength { 0, 50 } : first->length;
        y = first->word == Word::Vertical ? first->length : TransformLength { 0, 50 };
        return true;
    }
    std::optional<Place> const second = read(*values[1]);
    if (!second)
        return false;
    bool const swapped = first->word == Word::Vertical || second->word == Word::Horizontal;
    Place const& horizontal = swapped ? *second : *first;
    Place const& vertical = swapped ? *first : *second;
    // Written the other way round, both are keywords.
    if (swapped && (first->word == Word::Length || second->word == Word::Length))
        return false;
    if (horizontal.word == Word::Vertical || vertical.word == Word::Horizontal)
        return false;
    x = horizontal.length;
    y = vertical.length;
    return true;
}

// A position keyword or length along one axis of a background position.
std::optional<LengthPercent> position_component(ComponentValue const& value, LengthContext const& context,
    bool horizontal, bool& keyword)
{
    keyword = false;
    if (value.is_token(Token::Type::Ident)) {
        std::string_view const word = value.token().value;
        keyword = true;
        if (ascii_ci_equals(word, "center"))
            return LengthPercent::percent_of(50);
        if (horizontal && ascii_ci_equals(word, "left"))
            return LengthPercent::percent_of(0);
        if (horizontal && ascii_ci_equals(word, "right"))
            return LengthPercent::percent_of(100);
        if (!horizontal && ascii_ci_equals(word, "top"))
            return LengthPercent::percent_of(0);
        if (!horizontal && ascii_ci_equals(word, "bottom"))
            return LengthPercent::percent_of(100);
        keyword = false;
        return std::nullopt;
    }
    return parse_length_percent(value, context, false);
}

// A keyword of a position: the axis it names (0 across, 1 down, -1 either,
// for center) and the percentage it stands for.
struct PositionKeyword {
    int axis = -1;
    float percent = 50;
};

std::optional<PositionKeyword> position_keyword(ComponentValue const& value)
{
    if (is_ident(&value, "center"))
        return PositionKeyword { -1, 50 };
    if (is_ident(&value, "left"))
        return PositionKeyword { 0, 0 };
    if (is_ident(&value, "right"))
        return PositionKeyword { 0, 100 };
    if (is_ident(&value, "top"))
        return PositionKeyword { 1, 0 };
    if (is_ident(&value, "bottom"))
        return PositionKeyword { 1, 100 };
    return std::nullopt;
}

// A place written as an edge and an offset from it (css-backgrounds-3
// §3.6): from the left or the top as it is, from the right or the bottom
// as the whole less the offset.
LengthPercent offset_from_edge(PositionKeyword edge, std::optional<LengthPercent> const& offset)
{
    if (!offset)
        return LengthPercent::percent_of(edge.percent);
    if (edge.percent == 0)
        return *offset;
    switch (offset->kind) {
    case LengthPercent::Kind::Percent: return LengthPercent::percent_of(100 - offset->value);
    case LengthPercent::Kind::Calc: return LengthPercent::calc(-offset->value, 100 - offset->percent);
    case LengthPercent::Kind::Math: {
        CalcValue whole;
        whole.percent = 100;
        CalcValue from_far;
        from_far.expression = offset->expression;
        std::optional<CalcValue> const less = CalcEvaluator::scaled(from_far, -1);
        std::optional<CalcValue> const rest = less ? CalcEvaluator::made_of(LengthExpression::Op::Sum, { whole, *less }) : std::nullopt;
        return rest ? LengthPercent::math(rest->expression) : LengthPercent::percent_of(100);
    }
    default: return LengthPercent::calc(-offset->value, 100);
    }
}

// The three- and four-value forms of <bg-position>: two keywords, at least
// one of them an edge followed by its offset, one across and one down, in
// either order. `taken` is how many values it used; nullopt when the values
// from `from` are not one of these forms.
std::optional<BackgroundPosition> parse_edge_offset_position(Values const& values, std::size_t from,
    LengthContext const& context, std::size_t& taken, bool three_values = true)
{
    struct Part {
        PositionKeyword keyword;
        std::optional<LengthPercent> offset;
    };
    std::vector<Part> parts;
    std::size_t i = from;
    while (i < values.size() && parts.size() < 2) {
        std::optional<PositionKeyword> const keyword = position_keyword(*values[i]);
        if (!keyword)
            break;
        Part part { *keyword, std::nullopt };
        ++i;
        if (i < values.size() && !position_keyword(*values[i])) {
            if (std::optional<LengthPercent> const offset = parse_length_percent(*values[i], context, false)) {
                if (keyword->axis < 0)
                    return std::nullopt; // center takes no offset
                part.offset = offset;
                ++i;
            }
        }
        parts.push_back(part);
    }
    if (parts.size() != 2 || (!parts[0].offset && !parts[1].offset))
        return std::nullopt;
    // A <position> has no three-value form (css-values-4 §9.1): both edges
    // have their offsets, or neither.
    if (!three_values && (!parts[0].offset || !parts[1].offset))
        return std::nullopt;
    // Which part goes across: the one that says so, or the other one's other.
    int const first_axis = parts[0].keyword.axis >= 0 ? parts[0].keyword.axis
        : parts[1].keyword.axis >= 0                  ? 1 - parts[1].keyword.axis
                                                      : 0;
    int const second_axis = parts[1].keyword.axis >= 0 ? parts[1].keyword.axis : 1 - first_axis;
    if (first_axis == second_axis)
        return std::nullopt;
    BackgroundPosition position;
    Part const& across = first_axis == 0 ? parts[0] : parts[1];
    Part const& down = first_axis == 0 ? parts[1] : parts[0];
    position.x = offset_from_edge(across.keyword, across.offset);
    position.y = offset_from_edge(down.keyword, down.offset);
    taken = i - from;
    return position;
}

// <bg-position> from `from`: one or two values (keywords in either order
// when both are keywords), or the three- and four-value edge-and-offset
// forms. `taken` is how many values it used.
std::optional<BackgroundPosition> parse_background_position(Values const& values, std::size_t from,
    LengthContext const& context, std::size_t& taken, bool three_values)
{
    taken = 0;
    if (from >= values.size())
        return std::nullopt;
    if (std::optional<BackgroundPosition> const edged = parse_edge_offset_position(values, from, context, taken, three_values))
        return edged;
    taken = 0;
    bool key_a = false;
    bool key_b = false;
    std::optional<LengthPercent> const a_x = position_component(*values[from], context, true, key_a);
    std::optional<LengthPercent> const a_y = position_component(*values[from], context, false, key_a);
    if (!a_x && !a_y)
        return std::nullopt;
    BackgroundPosition position;
    if (from + 1 < values.size()) {
        ComponentValue const& second = *values[from + 1];
        std::optional<LengthPercent> const b_y = position_component(second, context, false, key_b);
        std::optional<LengthPercent> const b_x = position_component(second, context, true, key_b);
        if (a_x && b_y) {
            position.x = *a_x;
            position.y = *b_y;
            taken = 2;
            return position;
        }
        if (key_a && key_b && a_y && b_x) {
            position.x = *b_x;
            position.y = *a_y;
            taken = 2;
            return position;
        }
    }
    // One value: the other axis is centered.
    taken = 1;
    if (a_x) {
        position.x = *a_x;
        position.y = LengthPercent::percent_of(50);
    } else {
        position.x = LengthPercent::percent_of(50);
        position.y = *a_y;
    }
    return position;
}

// A <position> (css-values-4 §9.1) that is all of the values from `from`:
// one or two values, or two edges each with its offset. Two values are a
// horizontal one then a vertical one unless both are keywords.
std::optional<BackgroundPosition> parse_position(Values const& values, std::size_t from, LengthContext const& context)
{
    std::size_t taken = 0;
    std::optional<BackgroundPosition> const position = parse_background_position(values, from, context, taken, false);
    if (!position || from + taken != values.size())
        return std::nullopt;
    return position;
}

// <bg-size> from `from`: auto | cover | contain | [<length-percentage> | auto]{1,2}.
std::optional<BackgroundSize> parse_background_size(Values const& values, std::size_t from,
    LengthContext const& context, std::size_t& taken)
{
    taken = 0;
    if (from >= values.size())
        return std::nullopt;
    BackgroundSize size;
    ComponentValue const& first = *values[from];
    if (is_ident(&first, "cover") || is_ident(&first, "contain")) {
        size.kind = is_ident(&first, "cover") ? BackgroundSize::Kind::Cover : BackgroundSize::Kind::Contain;
        taken = 1;
        return size;
    }
    std::optional<LengthPercent> const width = parse_length_percent(first, context, true);
    if (!width || (width->kind == LengthPercent::Kind::Px && width->value < 0))
        return std::nullopt;
    size.width = *width;
    taken = 1;
    if (from + 1 < values.size()) {
        if (std::optional<LengthPercent> const height = parse_length_percent(*values[from + 1], context, true);
            height && !(height->kind == LengthPercent::Kind::Px && height->value < 0)) {
            size.height = *height;
            taken = 2;
        }
    }
    size.kind = size.width.is_auto() && size.height.is_auto() ? BackgroundSize::Kind::Auto
                                                                 : BackgroundSize::Kind::Lengths;
    return size;
}

// <repeat-style> from `from`: repeat-x | repeat-y | [repeat | space | round | no-repeat]{1,2}.
std::optional<BackgroundRepeatPair> parse_background_repeat(Values const& values, std::size_t from,
    std::size_t& taken)
{
    taken = 0;
    if (from >= values.size())
        return std::nullopt;
    auto const one = [](ComponentValue const& value) -> std::optional<BackgroundRepeat> {
        if (is_ident(&value, "repeat"))
            return BackgroundRepeat::Repeat;
        if (is_ident(&value, "space"))
            return BackgroundRepeat::Space;
        if (is_ident(&value, "round"))
            return BackgroundRepeat::Round;
        if (is_ident(&value, "no-repeat"))
            return BackgroundRepeat::NoRepeat;
        return std::nullopt;
    };
    BackgroundRepeatPair pair;
    if (is_ident(values[from], "repeat-x")) {
        pair.y = BackgroundRepeat::NoRepeat;
        taken = 1;
        return pair;
    }
    if (is_ident(values[from], "repeat-y")) {
        pair.x = BackgroundRepeat::NoRepeat;
        taken = 1;
        return pair;
    }
    std::optional<BackgroundRepeat> const x = one(*values[from]);
    if (!x)
        return std::nullopt;
    pair.x = *x;
    pair.y = *x;
    taken = 1;
    if (from + 1 < values.size()) {
        if (std::optional<BackgroundRepeat> const y = one(*values[from + 1])) {
            pair.y = *y;
            taken = 2;
        }
    }
    return pair;
}

// A mask layer's box (css-masking-1 §6.4, §6.5): a <geometry-box>, and for
// the -webkit- names the old one-word boxes too. No-clip is the caller's.
std::optional<MaskBox> parse_mask_box(ComponentValue const& value, bool webkit)
{
    if (is_ident(&value, "border-box") || (webkit && is_ident(&value, "border")))
        return MaskBox::BorderBox;
    if (is_ident(&value, "padding-box") || (webkit && is_ident(&value, "padding")))
        return MaskBox::PaddingBox;
    if (is_ident(&value, "content-box") || (webkit && is_ident(&value, "content")))
        return MaskBox::ContentBox;
    if (is_ident(&value, "margin-box"))
        return MaskBox::MarginBox;
    if (is_ident(&value, "fill-box"))
        return MaskBox::FillBox;
    if (is_ident(&value, "stroke-box"))
        return MaskBox::StrokeBox;
    if (is_ident(&value, "view-box"))
        return MaskBox::ViewBox;
    return std::nullopt;
}

std::optional<MaskMode> parse_mask_mode(ComponentValue const& value)
{
    if (is_ident(&value, "match-source"))
        return MaskMode::MatchSource;
    if (is_ident(&value, "alpha"))
        return MaskMode::Alpha;
    if (is_ident(&value, "luminance"))
        return MaskMode::Luminance;
    return std::nullopt;
}

// mask-composite's four operators; -webkit-mask-composite names the
// Porter-Duff operators themselves, as the engines that keep it do.
std::optional<MaskComposite> parse_mask_composite(ComponentValue const& value, bool webkit)
{
    static constexpr std::pair<std::string_view, MaskComposite> standard[] = {
        { "add", MaskComposite::Add },
        { "subtract", MaskComposite::Subtract },
        { "intersect", MaskComposite::Intersect },
        { "exclude", MaskComposite::Exclude },
    };
    static constexpr std::pair<std::string_view, MaskComposite> legacy[] = {
        { "clear", MaskComposite::Clear },
        { "copy", MaskComposite::Copy },
        { "source-over", MaskComposite::Add },
        { "source-in", MaskComposite::Intersect },
        { "source-out", MaskComposite::Subtract },
        { "source-atop", MaskComposite::SourceAtop },
        { "destination-over", MaskComposite::DestinationOver },
        { "destination-in", MaskComposite::DestinationIn },
        { "destination-out", MaskComposite::DestinationOut },
        { "destination-atop", MaskComposite::DestinationAtop },
        { "xor", MaskComposite::Exclude },
        { "plus-lighter", MaskComposite::PlusLighter },
    };
    if (!webkit) {
        for (auto const& [word, op] : standard) {
            if (is_ident(&value, word))
                return op;
        }
        return std::nullopt;
    }
    for (auto const& [word, op] : legacy) {
        if (is_ident(&value, word))
            return op;
    }
    return std::nullopt;
}

std::optional<BackgroundAttachment> parse_background_attachment(ComponentValue const* value)
{
    if (is_ident(value, "scroll"))
        return BackgroundAttachment::Scroll;
    if (is_ident(value, "fixed"))
        return BackgroundAttachment::Fixed;
    if (is_ident(value, "local"))
        return BackgroundAttachment::Local;
    return std::nullopt;
}

std::optional<BackgroundBox> parse_background_box(ComponentValue const& value)
{
    if (is_ident(&value, "border-box"))
        return BackgroundBox::BorderBox;
    if (is_ident(&value, "padding-box"))
        return BackgroundBox::PaddingBox;
    if (is_ident(&value, "content-box"))
        return BackgroundBox::ContentBox;
    return std::nullopt;
}

// linear-gradient(), radial-gradient() and conic-gradient(), repeating or
// not: the direction, or shape and center, then the color stops (a color with
// up to two positions) and the hints between them.
std::optional<Gradient> parse_gradient(ComponentValue const& value, LengthContext const& context, Color current)
{
    if (!value.is_function())
        return std::nullopt;
    std::string const name = lowercase_name(value.function().name);
    Gradient gradient;
    if (name == "linear-gradient" || name == "repeating-linear-gradient")
        gradient.kind = Gradient::Kind::Linear;
    else if (name == "radial-gradient" || name == "repeating-radial-gradient")
        gradient.kind = Gradient::Kind::Radial;
    else if (name == "conic-gradient" || name == "repeating-conic-gradient")
        gradient.kind = Gradient::Kind::Conic;
    else
        return std::nullopt;
    bool const conic = gradient.kind == Gradient::Kind::Conic;
    if (conic)
        gradient.angle = 0;
    gradient.repeating = name.starts_with("repeating");
    Values const all = significant(value.function().values);
    std::vector<Values> const args = split_commas(all);
    if (args.empty())
        return std::nullopt;
    std::size_t first_stop = 0;
    // The interpolation method may stand before or after the direction or
    // shape (css-images-4 §3.1): taken out, the rest is read as before.
    Values head = args[0];
    std::optional<InterpolationMethod> method;
    for (std::size_t at = 0; at < head.size(); ++at) {
        std::size_t end = at;
        if (std::optional<InterpolationMethod> const found = parse_interpolation_method(head, end)) {
            if (method || (at != 0 && end != head.size()))
                return std::nullopt;
            method = found;
            head.erase(head.begin() + static_cast<std::ptrdiff_t>(at), head.begin() + static_cast<std::ptrdiff_t>(end));
            if (head.empty())
                first_stop = 1;
            break;
        }
    }
    if (gradient.kind == Gradient::Kind::Linear && !head.empty()) {
        if (std::optional<float> const angle = parse_angle(*head[0]); angle && head.size() == 1) {
            gradient.angle = *angle;
            first_stop = 1;
        } else if (is_ident(head[0], "to")) {
            bool top = false;
            bool bottom = false;
            bool left = false;
            bool right = false;
            for (std::size_t i = 1; i < head.size(); ++i) {
                if (is_ident(head[i], "top"))
                    top = true;
                else if (is_ident(head[i], "bottom"))
                    bottom = true;
                else if (is_ident(head[i], "left"))
                    left = true;
                else if (is_ident(head[i], "right"))
                    right = true;
                else
                    return std::nullopt;
            }
            if (head.size() < 2 || head.size() > 3 || (left && right) || (top && bottom))
                return std::nullopt;
            if ((top || bottom) && (left || right)) {
                gradient.corner = top ? (left ? Gradient::Corner::TopLeft : Gradient::Corner::TopRight)
                                      : (left ? Gradient::Corner::BottomLeft : Gradient::Corner::BottomRight);
            } else {
                gradient.angle = top ? 0.0f : bottom ? 180.0f : left ? 270.0f : 90.0f;
            }
            first_stop = 1;
        }
    } else if (gradient.kind == Gradient::Kind::Radial && !head.empty()) {
        bool consumed = false;
        bool shaped = false;
        bool sized = false;
        std::size_t i = 0;
        while (i < head.size()) {
            ComponentValue const& item = *head[i];
            if (is_ident(&item, "circle")) {
                gradient.shape = Gradient::Shape::Circle;
                shaped = true;
            } else if (is_ident(&item, "ellipse")) {
                gradient.shape = Gradient::Shape::Ellipse;
                shaped = true;
            } else if (is_ident(&item, "closest-side")) {
                gradient.extent = Gradient::Extent::ClosestSide;
            } else if (is_ident(&item, "closest-corner")) {
                gradient.extent = Gradient::Extent::ClosestCorner;
            } else if (is_ident(&item, "farthest-side")) {
                gradient.extent = Gradient::Extent::FarthestSide;
            } else if (is_ident(&item, "farthest-corner")) {
                gradient.extent = Gradient::Extent::FarthestCorner;
            } else if (is_ident(&item, "at")) {
                // The position is the last of it.
                std::optional<BackgroundPosition> const center = parse_position(head, i + 1, context);
                if (!center)
                    return std::nullopt;
                gradient.center_x = center->x;
                gradient.center_y = center->y;
                i = head.size();
                consumed = true;
                continue;
            } else if (std::optional<LengthPercent> const radius = parse_length_percent(item, context, false); radius && !gradient.radius_y) {
                // A size written out: one length, a circle's; two, an ellipse's.
                if ((radius->kind == LengthPercent::Kind::Px || radius->kind == LengthPercent::Kind::Percent) && radius->value < 0)
                    return std::nullopt;
                (gradient.radius_x ? gradient.radius_y : gradient.radius_x) = radius;
                sized = true;
            } else {
                break;
            }
            consumed = true;
            ++i;
        }
        if (consumed) {
            if (i != head.size())
                return std::nullopt;
            if (sized) {
                bool const ellipse = gradient.radius_y.has_value();
                if (shaped && (gradient.shape == Gradient::Shape::Ellipse) != ellipse)
                    return std::nullopt;
                gradient.shape = ellipse ? Gradient::Shape::Ellipse : Gradient::Shape::Circle;
                if (!ellipse && gradient.radius_x->kind != LengthPercent::Kind::Px)
                    return std::nullopt; // a circle's radius is a length
            }
            first_stop = 1;
        }
    }
    if (conic && !head.empty()) {
        // [ from <angle> ]? [ at <position> ]? (css-images-4 §3.3)
        std::size_t i = 0;
        if (is_ident(head[i], "from")) {
            std::optional<float> const angle = head.size() > 1 ? parse_angle(*head[1]) : std::nullopt;
            if (!angle)
                return std::nullopt;
            gradient.angle = *angle;
            i = 2;
        }
        if (i < head.size() && is_ident(head[i], "at")) {
            std::optional<BackgroundPosition> const center = parse_position(head, i + 1, context);
            if (!center)
                return std::nullopt;
            gradient.center_x = center->x;
            gradient.center_y = center->y;
            i = head.size();
        }
        if (i > 0) {
            if (i != head.size())
                return std::nullopt;
            first_stop = 1;
        }
    }
    // A position along the line: a length or a percentage; around a cone an
    // angle or a percentage, kept as a share of the turn.
    // A calculation that mixes angles and percentages: worked as one of
    // lengths and percentages with each angle written as its degrees, which
    // gives the two parts apart.
    std::function<ComponentValue(ComponentValue const&)> const angles_as_lengths = [&](ComponentValue const& part) {
        ComponentValue copy = part;
        if (part.is_token(Token::Type::Dimension)) {
            if (std::optional<float> const degrees = angle_token(part)) {
                Token token = part.token();
                token.numeric_value = static_cast<double>(*degrees);
                token.unit = "px";
                copy.value = std::move(token);
            }
        } else if (part.is_function()) {
            FunctionValue call = part.function();
            for (ComponentValue& inner : call.values)
                inner = angles_as_lengths(inner);
            copy.value = std::move(call);
        } else if (part.is_block()) {
            SimpleBlock block = part.block();
            for (ComponentValue& inner : block.values)
                inner = angles_as_lengths(inner);
            copy.value = std::move(block);
        }
        return copy;
    };
    auto const stop_position = [&](ComponentValue const& written) -> std::optional<LengthPercent> {
        if (!conic)
            return parse_length_percent(written, context, false);
        if (std::optional<float> const angle = parse_angle(written))
            return LengthPercent::percent_of(*angle / 3.6f);
        std::optional<LengthPercent> const share = parse_length_percent(written, context, false);
        if (share && share->kind == LengthPercent::Kind::Percent)
            return share;
        if (!written.is_function())
            return std::nullopt;
        LengthContext unscaled = context;
        unscaled.device_scale = 1;
        std::optional<LengthPercent> const mixed = parse_length_percent(angles_as_lengths(written), unscaled, false);
        if (!mixed || (mixed->kind != LengthPercent::Kind::Calc && mixed->kind != LengthPercent::Kind::Px))
            return std::nullopt;
        return LengthPercent::percent_of(mixed->value / 3.6f + (mixed->kind == LengthPercent::Kind::Calc ? mixed->percent : 0.0f));
    };
    for (std::size_t a = first_stop; a < args.size(); ++a) {
        Values const& arg = args[a];
        if (arg.empty() || arg.size() > 3)
            return std::nullopt;
        std::optional<ColorF> const wide = parse_color_component_wide(*arg[0], current);
        if (!wide) {
            // A hint, which stands between two stops.
            std::optional<LengthPercent> const at = arg.size() == 1 ? stop_position(*arg[0]) : std::nullopt;
            if (!at || gradient.stops.empty() || gradient.stops.back().hint || a + 1 == args.size())
                return std::nullopt;
            GradientStop hint;
            hint.hint = true;
            hint.position = at;
            gradient.stops.push_back(hint);
            continue;
        }
        GradientStop stop;
        stop.color = to_display_color(*wide);
        stop.wide = { static_cast<float>(wide->r), static_cast<float>(wide->g), static_cast<float>(wide->b),
            static_cast<float>(wide->alpha) };
        if (arg.size() >= 2) {
            std::optional<LengthPercent> const position = stop_position(*arg[1]);
            if (!position)
                return std::nullopt;
            stop.position = position;
        }
        gradient.stops.push_back(stop);
        if (arg.size() == 3) {
            std::optional<LengthPercent> const position = stop_position(*arg[2]);
            if (!position)
                return std::nullopt;
            GradientStop second = stop;
            second.position = position;
            gradient.stops.push_back(second);
        }
    }
    if (gradient.stops.empty())
        return std::nullopt;
    if (gradient.stops.size() == 1) {
        // One color stop alone (css-images-4 §3.5): that color everywhere.
        gradient.single_stop = true;
        gradient.stops.push_back(gradient.stops.front());
    }
    if (method && first_stop == 0)
        return std::nullopt; // a method and nothing else read as a direction or shape
    // OKLab when any stop is written past the legacy syntaxes (css-color-4 §12.2).
    InterpolationMethod usual;
    for (std::size_t a = first_stop; a < args.size(); ++a) {
        if (!args[a].empty() && is_non_legacy_color(*args[a][0]))
            usual.space = InterpolationSpace::Oklab;
    }
    gradient.method_said = method && (method->space != usual.space || method->hue != usual.hue);
    if (!method)
        method = usual;
    gradient.interpolation_space = static_cast<std::uint8_t>(method->space);
    gradient.hue_interpolation = static_cast<std::uint8_t>(method->hue);
    return gradient;
}

std::optional<BackgroundImage> parse_background_image(ComponentValue const& value, LengthContext const& context,
    Color current, net::Url const* base);

// A <resolution> in dppx: a dimension, or a calculation in the resolution
// units (css-values-4 §10: sums of resolutions, products and quotients by
// numbers). nullopt for anything else. `known` is cleared when the value
// is a calculation that cannot be worked out here (one that asks the
// element something): it is then valid, and taken as 1.
std::optional<double> resolution_dppx(ComponentValue const& value, bool& known)
{
    struct Term {
        double value = 0;
        bool resolution = false;
    };
    auto const of_dimension = [](Token const& token) -> std::optional<double> {
        std::string_view const unit = token.unit;
        if (ascii_ci_equals(unit, "x") || ascii_ci_equals(unit, "dppx"))
            return token.numeric_value;
        if (ascii_ci_equals(unit, "dpi"))
            return token.numeric_value / 96.0;
        if (ascii_ci_equals(unit, "dpcm"))
            return token.numeric_value * 2.54 / 96.0;
        return std::nullopt;
    };
    if (value.is_token(Token::Type::Dimension))
        return of_dimension(value.token());
    if (!value.is_function() || !ascii_ci_equals(value.function().name, "calc"))
        return std::nullopt;
    // sum := product [ ('+' | '-') product ]*, product := unit [ ('*' | '/') unit ]*
    struct Reader {
        std::function<std::optional<double>(Token const&)> dimension;
        bool* known;
        std::optional<Term> unit(ComponentValue const& item)
        {
            if (item.is_token(Token::Type::Number))
                return Term { item.token().numeric_value, false };
            if (item.is_token(Token::Type::Dimension)) {
                std::optional<double> const dppx = dimension(item.token());
                return dppx ? std::optional(Term { *dppx, true }) : std::nullopt;
            }
            if (item.is_block() && item.block().open == Token::Type::OpenParen)
                return sum(significant(item.block().values));
            if (item.is_function() && ascii_ci_equals(item.function().name, "calc"))
                return sum(significant(item.function().values));
            if (item.is_function()) {
                // sign(), sibling-index() and their like: a number this does not work out.
                *known = false;
                return Term { 1, false };
            }
            return std::nullopt;
        }
        std::optional<Term> product(Values const& items, std::size_t& at)
        {
            if (at >= items.size())
                return std::nullopt;
            std::optional<Term> left = unit(*items[at++]);
            while (left && at < items.size() && items[at]->is_token(Token::Type::Delim)
                && (items[at]->token().delim == U'*' || items[at]->token().delim == U'/')) {
                bool const times = items[at]->token().delim == U'*';
                if (++at >= items.size())
                    return std::nullopt;
                std::optional<Term> const right = unit(*items[at++]);
                if (!right || (right->resolution && (left->resolution || !times)))
                    return std::nullopt;
                if (!times && right->value == 0)
                    return std::nullopt;
                left = Term { times ? left->value * right->value : left->value / right->value, left->resolution || right->resolution };
            }
            return left;
        }
        std::optional<Term> sum(Values const& items)
        {
            std::size_t at = 0;
            std::optional<Term> left = product(items, at);
            while (left && at < items.size()) {
                if (!items[at]->is_token(Token::Type::Delim) || (items[at]->token().delim != U'+' && items[at]->token().delim != U'-'))
                    return std::nullopt;
                bool const plus = items[at]->token().delim == U'+';
                ++at;
                std::optional<Term> const right = product(items, at);
                if (!right || right->resolution != left->resolution)
                    return std::nullopt;
                left = Term { plus ? left->value + right->value : left->value - right->value, left->resolution };
            }
            return left;
        }
    };
    Reader reader { of_dimension, &known };
    std::optional<Term> const whole = reader.sum(significant(value.function().values));
    if (!whole || !whole->resolution)
        return std::nullopt;
    return std::max(0.0, whole->value); // a calculation below nothing is held at it
}

// image-set() (css-images-4 §2.4): the picture whose resolution suits the
// screen best — the least that is enough, else the most there is — of the
// ones in a format that is read here. Every option is kept as written.
std::optional<BackgroundImage> parse_image_set(FunctionValue const& set, LengthContext const& context, Color current, net::Url const* base)
{
    std::optional<BackgroundImage> best;
    auto written = std::make_shared<ImageSet>();
    std::vector<std::vector<ComponentValue const*>> const options = split_commas(significant(set.values));
    if (options.empty())
        return std::nullopt;
    for (std::vector<ComponentValue const*> const& option : options) {
        std::optional<BackgroundImage> image;
        std::optional<float> resolution;
        std::optional<std::string> type;
        bool readable = true;
        for (ComponentValue const* part : option) {
            if (!image) {
                if (part->is_token(Token::Type::String)) {
                    Token url = part->token();
                    url.type = Token::Type::Url;
                    image = parse_background_image(ComponentValue { std::move(url) }, context, current, base);
                } else if (std::optional<std::string> const named = url_of(*part); named && named->empty()) {
                    image = BackgroundImage {}; // url(""): an option that names nothing
                } else if (!part->is_function()
                    || (!ascii_ci_equals(part->function().name, "image-set") && !ascii_ci_equals(part->function().name, "-webkit-image-set")
                        && !ascii_ci_equals(part->function().name, "cross-fade") && !ascii_ci_equals(part->function().name, "image"))) {
                    image = parse_background_image(*part, context, current, base);
                    if (image && image->none())
                        return std::nullopt; // `none` is not an image
                }
                if (!image)
                    return std::nullopt;
                continue;
            }
            if (part->is_function() && ascii_ci_equals(part->function().name, "type") && !type) {
                std::vector<ComponentValue const*> const name = significant(part->function().values);
                if (name.size() != 1 || !name[0]->is_token(Token::Type::String))
                    return std::nullopt;
                type = name[0]->token().value;
                static constexpr std::string_view known[] = { "image/png", "image/jpeg", "image/jpg", "image/gif", "image/webp", "image/svg+xml", "image/bmp", "image/x-icon" };
                readable = std::any_of(std::begin(known), std::end(known), [&](std::string_view one) { return ascii_ci_equals(*type, one); });
                continue;
            }
            if (resolution)
                return std::nullopt;
            bool known = true;
            std::optional<double> const dppx = resolution_dppx(*part, known);
            // A resolution written out is not below nothing; a calculation is held there.
            if (!dppx || (part->is_token(Token::Type::Dimension) && *dppx < 0))
                return std::nullopt;
            resolution = static_cast<float>(*dppx);
        }
        if (!image)
            return std::nullopt;
        written->options.push_back({ *image, resolution.value_or(1.0f), type });
        // An option of no resolution at all, or naming nothing, is never the one shown.
        if (!readable || image->none() || resolution.value_or(1.0f) <= 0)
            continue;
        image->resolution = resolution.value_or(1.0f);
        float const wanted = context.device_scale;
        auto const better = [&](float a, float b) { return b < wanted ? a > b : a >= wanted && a < b; };
        if (!best || better(image->resolution, best->resolution))
            best = std::move(image);
    }
    // None that can be read draws nothing, and the declaration stands.
    BackgroundImage chosen = best ? std::move(*best) : BackgroundImage {};
    chosen.set = std::move(written);
    return chosen;
}

// A picture of one color (css-images-4 §2.3): the gradient of that stop.
BackgroundImage flat_image(ColorF const& color)
{
    Gradient gradient;
    GradientStop stop;
    stop.color = to_display_color(color);
    stop.wide = { static_cast<float>(color.r), static_cast<float>(color.g), static_cast<float>(color.b), static_cast<float>(color.alpha) };
    gradient.stops = { stop, stop };
    gradient.single_stop = true;
    BackgroundImage image;
    image.gradient = std::make_shared<Gradient const>(std::move(gradient));
    image.flat = true;
    return image;
}

// cross-fade( [ [ <image> | <color> ] && <percentage [0,100]>? ]# ) (css-images-4 §2.6).
std::optional<BackgroundImage> parse_cross_fade(FunctionValue const& call, LengthContext const& context, Color current, net::Url const* base)
{
    auto fade = std::make_shared<CrossFade>();
    for (Values const& argument : split_commas(significant(call.values))) {
        CrossFade::Part part;
        bool imaged = false;
        for (ComponentValue const* item : argument) {
            if (!part.percent) {
                // A percentage, or a calculation that comes to one.
                std::optional<LengthPercent> const share
                    = item->is_token(Token::Type::Percentage) || (item->is_function() && !imaged && !parse_color_component_wide(*item, current))
                    ? parse_length_percent(*item, context, false)
                    : std::nullopt;
                if (share && share->kind == LengthPercent::Kind::Percent) {
                    if (item->is_token(Token::Type::Percentage) && (share->value < 0 || share->value > 100))
                        return std::nullopt;
                    part.percent = std::clamp(share->value, 0.0f, 100.0f);
                    continue;
                }
            }
            if (imaged)
                return std::nullopt;
            if (std::optional<ColorF> const color = parse_color_component_wide(*item, current)) {
                part.image = flat_image(*color);
                part.color = true;
            } else if (std::optional<BackgroundImage> image = parse_background_image(*item, context, current, base); image && !image->none()) {
                part.image = std::move(*image);
            } else {
                return std::nullopt;
            }
            imaged = true;
        }
        if (!imaged)
            return std::nullopt;
        fade->parts.push_back(std::move(part));
    }
    if (fade->parts.empty())
        return std::nullopt;
    // The share of each: its own, or what the others leave, in equal parts
    // (never below nothing); together past the whole, all brought down to it.
    double given = 0;
    std::size_t unsaid = 0;
    for (CrossFade::Part const& part : fade->parts) {
        given += static_cast<double>(part.percent.value_or(0.0f));
        unsaid += part.percent ? 0u : 1u;
    }
    double const each = unsaid > 0 ? std::max(0.0, 100.0 - given) / static_cast<double>(unsaid) : 0.0;
    double const total = given + each * static_cast<double>(unsaid);
    double const scale = total > 100 ? 100 / total : 1;
    bool const colors = std::all_of(fade->parts.begin(), fade->parts.end(), [](CrossFade::Part const& part) { return part.image.flat; });
    BackgroundImage image;
    if (colors) {
        // Colors alone: the one color they make, mixed premultiplied; what
        // the shares leave of the whole is left clear.
        double r = 0, g = 0, b = 0, alpha = 0;
        for (CrossFade::Part const& part : fade->parts) {
            double const share = static_cast<double>(part.percent ? *part.percent : static_cast<float>(each)) * scale / 100.0;
            std::array<float, 4> const& wide = part.image.gradient->stops.front().wide;
            double const a = static_cast<double>(wide[3]) * share;
            r += static_cast<double>(wide[0]) * a;
            g += static_cast<double>(wide[1]) * a;
            b += static_cast<double>(wide[2]) * a;
            alpha += a;
        }
        ColorF mixed;
        mixed.alpha = alpha;
        if (alpha > 0) {
            mixed.r = r / alpha;
            mixed.g = g / alpha;
            mixed.b = b / alpha;
        }
        image = flat_image(mixed);
        image.flat = false;
    }
    image.fade = std::move(fade);
    return image;
}

// <bg-image>: none, a url() resolved against `base`, a gradient, or one of
// the functions that make an image of others.
std::optional<BackgroundImage> parse_background_image(ComponentValue const& value, LengthContext const& context,
    Color current, net::Url const* base)
{
    if (is_ident(&value, "none"))
        return BackgroundImage {};
    if (value.is_function() && (ascii_ci_equals(value.function().name, "image-set") || ascii_ci_equals(value.function().name, "-webkit-image-set")))
        return parse_image_set(value.function(), context, current, base);
    if (value.is_function() && (ascii_ci_equals(value.function().name, "cross-fade") || ascii_ci_equals(value.function().name, "-webkit-cross-fade")))
        return parse_cross_fade(value.function(), context, current, base);
    if (value.is_function() && ascii_ci_equals(value.function().name, "image")) {
        // image( <color> ): the one form of it there is a use for yet.
        Values const arguments = significant(value.function().values);
        if (arguments.size() != 1)
            return std::nullopt;
        std::optional<ColorF> const color = parse_color_component_wide(*arguments[0], current);
        return color ? std::optional(flat_image(*color)) : std::nullopt;
    }
    if (value.is_function() && ascii_ci_equals(value.function().name, "light-dark")) {
        // light-dark( <image> | none, <image> | none ) (css-color-5 §8):
        // the light one, as its colors are, while no color-scheme asks for dark.
        std::vector<Values> const sides = split_commas(significant(value.function().values));
        if (sides.size() != 2 || sides[0].size() != 1 || sides[1].size() != 1)
            return std::nullopt;
        // (`none` there is a picture of nothing, not the absence of one.)
        auto const side = [&](ComponentValue const& written) -> std::optional<BackgroundImage> {
            if (is_ident(&written, "none"))
                return flat_image(ColorF { 0, 0, 0, 0 });
            return parse_background_image(written, context, current, base);
        };
        std::optional<BackgroundImage> const light = side(*sides[0][0]);
        std::optional<BackgroundImage> const dark = side(*sides[1][0]);
        // (Both must be images; the one shown is the used color scheme's.)
        return light && dark ? (dark_colors() ? dark : light) : std::nullopt;
    }
    if (std::optional<std::string> const url = url_of(value)) {
        BackgroundImage image;
        std::optional<net::Url> const resolved = net::parse_url(*url, base);
        // The fragment stays: an SVG picture is framed by the view it names.
        image.url = resolved ? resolved->serialize() : *url;
        if (image.url.empty())
            return std::nullopt;
        return image;
    }
    if (std::optional<Gradient> gradient = parse_gradient(value, context, current)) {
        BackgroundImage image;
        image.gradient = std::make_shared<Gradient const>(std::move(*gradient));
        return image;
    }
    return std::nullopt;
}

// A <mask-reference> (css-masking-1 §6.2): an image as a background takes
// it, or a url() naming an SVG mask element in the document, kept as its
// fragment ("#id") rather than resolved into a fetch of the page itself.
std::optional<BackgroundImage> parse_mask_image(ComponentValue const& value, LengthContext const& context,
    Color current, net::Url const* base)
{
    if (std::optional<std::string> const url = url_of(value); url && url->starts_with('#')) {
        if (url->size() == 1)
            return std::nullopt;
        BackgroundImage image;
        image.url = *url;
        return image;
    }
    return parse_background_image(value, context, current, base);
}

// A hash of text, and of component values token by token, for a rule's
// signature.
void hash_text(std::string_view text, std::uint64_t& hash)
{
    for (char const c : text) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 1099511628211ull;
    }
    hash ^= 0xff;
    hash *= 1099511628211ull;
}

void hash_values(std::vector<ComponentValue> const& values, std::uint64_t& hash)
{
    auto const mix = [&hash](std::string_view text) { hash_text(text, hash); };
    for (ComponentValue const& value : values) {
        if (value.is_token()) {
            Token const& token = value.token();
            mix(std::to_string(static_cast<int>(token.type)));
            mix(token.value);
            mix(token.unit);
            mix(std::to_string(token.numeric_value));
            if (token.type == Token::Type::Delim)
                mix(std::to_string(static_cast<std::uint32_t>(token.delim)));
        } else if (value.is_function()) {
            mix(value.function().name);
            hash_values(value.function().values, hash);
            mix(")");
        } else {
            mix(std::to_string(static_cast<int>(value.block().open)));
            hash_values(value.block().values, hash);
            mix("]");
        }
    }
}

// An @keyframes rule read (css-animations-1 §4, §5): its name an identifier
// or a string; each keyframe's selector `from`, `to` or percentages, a
// keyframe with a selector that is none of these left out; in a keyframe,
// an important declaration and the animation properties are ignored, but
// animation-timing-function and animation-composition, which are the
// keyframe's own easing and composite operation.
std::shared_ptr<KeyframesRule const> keyframes_rule(AtRule const& at)
{
    std::vector<ComponentValue const*> const prelude = significant(at.prelude);
    if (prelude.size() != 1 || !at.has_block)
        return nullptr;
    auto rule = std::make_shared<KeyframesRule>();
    if (prelude[0]->is_token(Token::Type::String)) {
        rule->name = prelude[0]->token().value;
    } else if (prelude[0]->is_token(Token::Type::Ident)) {
        std::string_view const name = prelude[0]->token().value;
        for (std::string_view const reserved : { "none", "initial", "inherit", "unset", "revert", "revert-layer", "default" }) {
            if (ascii_ci_equals(name, reserved))
                return nullptr;
        }
        rule->name = std::string(name);
    } else {
        return nullptr;
    }
    std::uint64_t hash = 14695981039346656037ull;
    hash_values(at.prelude, hash);
    for (Rule const& child : at.child_rules) {
        if (!child.is_qualified())
            continue;
        QualifiedRule const& keyframe = child.qualified();
        KeyframesRule::Frame frame;
        bool valid = true;
        bool expecting = true;
        for (ComponentValue const& part : keyframe.prelude) {
            if (part.is_token(Token::Type::Whitespace))
                continue;
            if (part.is_token(Token::Type::Comma)) {
                valid = valid && !expecting;
                expecting = true;
                continue;
            }
            if (!expecting) {
                valid = false;
                break;
            }
            expecting = false;
            if (part.is_token(Token::Type::Ident) && ascii_ci_equals(part.token().value, "from"))
                frame.offsets.push_back(0);
            else if (part.is_token(Token::Type::Ident) && ascii_ci_equals(part.token().value, "to"))
                frame.offsets.push_back(1);
            else if (part.is_token(Token::Type::Percentage) && part.token().numeric_value >= 0 && part.token().numeric_value <= 100)
                frame.offsets.push_back(part.token().numeric_value / 100);
            else
                valid = false;
        }
        if (!valid || expecting || frame.offsets.empty())
            continue;
        hash_values(keyframe.prelude, hash);
        for (Declaration const& declaration : keyframe.declarations) {
            if (declaration.important)
                continue;
            std::string const name = lowercase_name(declaration.name);
            if (name == "animation-timing-function") {
                if (std::optional<Easing> const easing = parse_easing(declaration.value))
                    frame.easing = easing;
                continue;
            }
            if (name == "animation-composition") {
                std::vector<ComponentValue const*> const words = significant(declaration.value);
                if (words.size() == 1 && words[0]->is_token(Token::Type::Ident)) {
                    std::string_view const word = words[0]->token().value;
                    if (ascii_ci_equals(word, "replace"))
                        frame.composite = CompositeOperation::Replace;
                    else if (ascii_ci_equals(word, "add"))
                        frame.composite = CompositeOperation::Add;
                    else if (ascii_ci_equals(word, "accumulate"))
                        frame.composite = CompositeOperation::Accumulate;
                }
                continue;
            }
            if (is_not_animatable(name))
                continue;
            hash_text(declaration.name, hash);
            hash_values(declaration.value, hash);
            frame.values.push_back({ declaration.name.starts_with("--") ? declaration.name : name, declaration.value, {}, std::nullopt, nullptr });
        }
        if (frame.easing)
            hash_text(frame.easing->serialize(), hash);
        if (frame.composite)
            hash_text(std::to_string(static_cast<int>(*frame.composite)), hash);
        rule->frames.push_back(std::move(frame));
    }
    rule->signature = hash;
    return rule;
}

// One of a shadow tree's sheets as last read: which sheet, which version of
// it (each_shadow_sheet).
struct ShadowSheetMark {
    std::uint64_t sheet = 0;
    std::uint64_t version = 0;
    bool operator==(ShadowSheetMark const&) const = default;
};

// A <time> in ms (the resolver's own reader, defined after it).
std::optional<double> time_in_ms(ComponentValue const& value);

// How an initial value's parts are read: nothing of an element in it, so
// against no element at all.
ValueReaders initial_value_readers(MediaContext const& media)
{
    ValueReaders readers;
    readers.device_scale = media.device_scale;
    LengthContext context;
    context.device_scale = media.device_scale;
    context.viewport_width = media.width;
    context.viewport_height = media.height;
    readers.length = [context](ComponentValue const& value, bool percent_too) { return parse_length_percent(value, context, false, percent_too); };
    readers.number = [](ComponentValue const& value) { return parse_number_value(value); };
    readers.percentage = [](ComponentValue const& value) { return parse_percentage_value(value); };
    readers.color = [](ComponentValue const& value) { return parse_color_component(value, Color::rgb(0, 0, 0)); };
    readers.time = [](ComponentValue const& value) { return time_in_ms(value); };
    readers.angle = [](ComponentValue const& value) -> std::optional<double> {
        std::optional<float> const degrees = parse_angle(value);
        return degrees ? std::optional(static_cast<double>(*degrees)) : std::nullopt;
    };
    return readers;
}

ValueReaders const& plain_value_readers()
{
    static ValueReaders const readers = initial_value_readers(MediaContext {});
    return readers;
}

// --- Styles shared between elements ------------------------------------------
//
// The cascade of one list of declarations under one set of inherited values
// comes to one style, whichever element it is for, and a page's thousand
// list items match the same rules under parents that hand down the same
// values. Each such cascade is kept with the rules it is of (a RuleSet), by
// its declarations in cascade order (each with the tree it reached the
// element from) and the parent it ran under, and taken again by every
// element the same holds for, in this resolution and the ones after it.
//
// Not shared, because the cascade then reads more than those two: a style
// attribute or presentational hints (the element's own declarations),
// animations, a control's look, a declared language, the root (whose font
// size is what rem means), a keyword that rolls the cascade back, a property
// that takes its parent's value by keyword though it does not inherit, a
// container query length, a counter style looked up from the element's own
// tree, a length measured from a font's face (the page's fonts come and go).
//
// What every kept style was made under, and forgets them all when it moves:
// the set's generation (its viewport, its say on style attributes), the
// root's font size and line height, the registered custom properties. A
// whole resolution starts with none kept.
using OwnDeclarations = std::shared_ptr<std::vector<Declaration> const>;
struct SharedStyle {
    // The target, and for a control what the cascade reads of it besides
    // (bit 3 a control, bit 4 one that takes text).
    std::size_t kind = 0;
    std::vector<std::pair<Declaration const*, int>> declarations; // each with its tree context
    // The element's own declarations among them (its style attribute's, its
    // presentational hints'), held so that their addresses stay theirs.
    OwnDeclarations attribute;
    OwnDeclarations hints;
    std::shared_ptr<ComputedStyle const> parent; // the style it was cascaded under
    // A property took the parent's value by keyword though it does not
    // inherit: the parent is then compared whole, not by what it hands down.
    bool reads_whole_parent = false;
    ComputedStyle style; // what the declarations came to, before finish_cascade
    // What the cascade left in the resolver for the declarations applied
    // to the box after it (a keyframe's, a position try's): put back for
    // an element that takes the style.
    FontRatios own_ratios;
    LineHeight styled_line;
    float styled_line_font_size = 16;
};
struct SharedStyles {
    std::unordered_multimap<std::uint64_t, SharedStyle> kept;
    std::uint64_t generation = 0;
    float root_font_size = -1;
    LineHeight root_line;
    bool root_vertical = false;
    std::uint64_t registrations = 0;
    // The parent of the style kept last: the next is most often a sibling's.
    std::shared_ptr<ComputedStyle const> last_parent;
    // A style attribute's declarations and an element's presentational
    // hints', parsed once for each text: elements that say the same thing
    // cascade the same declarations, and so share what they come to.
    std::unordered_map<std::string, OwnDeclarations> own_declarations;
    // The custom properties the sheets' declarations settle to, kept so that
    // every element one of them wins for shares the one object and its
    // tokens: a rule that sets forty of them on every element would
    // otherwise cost each element forty copies. By the declaration alone
    // where its value refers to no other property; else by the declaration
    // and the set its references were read from, which the entry keeps.
    std::unordered_map<Declaration const*, CustomProperties::Entry> settled_plain;
    struct SettledWith {
        std::shared_ptr<CustomProperties const> inherited;
        CustomProperties::Entry entry;
    };
    struct SettledKey {
        Declaration const* declaration = nullptr;
        CustomProperties const* inherited = nullptr;
        bool operator==(SettledKey const&) const = default;
    };
    struct SettledKeyHash {
        std::size_t operator()(SettledKey const& key) const
        {
            return std::hash<void const*>()(key.declaration) * 31 + std::hash<void const*>()(key.inherited);
        }
    };
    std::unordered_map<SettledKey, SettledWith, SettledKeyHash> settled_with;
    OwnDeclarations declarations_of(std::string const& text)
    {
        if (auto const found = own_declarations.find(text); found != own_declarations.end())
            return found->second;
        // (Bounded: a page that writes a new style attribute for every
        // element it makes starts over here, and the kept styles with it.)
        if (own_declarations.size() >= 4096) {
            own_declarations.clear();
            forget();
        }
        return own_declarations.emplace(text, std::make_shared<std::vector<Declaration> const>(parse_declaration_list(text))).first->second;
    }
    void forget()
    {
        kept.clear();
        last_parent.reset();
    }
};

struct RuleSet {
    std::vector<CompiledRule> rules;

    // The @keyframes rules by name, each with its layer (a node while the
    // sheets are compiled, a place after) and its order: the one a name
    // finds is the last in the strongest layer (css-animations-1 §4,
    // css-cascade-5 §6.4.3).
    struct KeyframesEntry {
        std::shared_ptr<KeyframesRule const> rule;
        int layer = 0;
        int order = 0;
    };
    std::unordered_map<std::string, std::vector<KeyframesEntry>> keyframes;
    // The @property rules (css-properties-values-api-1 §3): of the rules
    // for one name the one in the strongest cascade layer wins, and in one
    // layer the last (css-cascade-5 §6.4.5). Null while there are none.
    std::shared_ptr<Registrations const> property_rules;
    struct PropertyRuleEntry {
        Registration registration;
        int layer = 0; // the layer's node while the sheets are compiled
        int order = 0;
    };
    std::vector<PropertyRuleEntry> property_rules_read;
    // The rules settled against each other: after every sheet is compiled
    // and the layers have their places.
    void settle_property_rules(std::vector<int> const& place)
    {
        if (property_rules_read.empty())
            return;
        Registrations settled;
        std::unordered_map<std::string, std::pair<int, int>> standing; // a name's winner so far: its layer's place and its order
        for (PropertyRuleEntry const& entry : property_rules_read) {
            int const at = place.empty() ? 0 : place[static_cast<std::size_t>(entry.layer)];
            auto const found = standing.find(entry.registration.name);
            if (found != standing.end() && (found->second.first > at || (found->second.first == at && found->second.second > entry.order)))
                continue;
            standing[entry.registration.name] = { at, entry.order };
            settled.insert_or_assign(entry.registration.name, entry.registration);
        }
        property_rules = std::make_shared<Registrations const>(std::move(settled));
    }
    // The @counter-style rules (css-counter-styles-3 §3) as read, and the
    // one of each name that stands: the last in the strongest layer among
    // those that define a style.
    struct CounterStyleEntry {
        CounterStyleRule rule;
        int layer = 0; // the layer's node while the sheets are compiled
        int order = 0;
    };
    std::vector<CounterStyleEntry> counter_styles_read;
    std::unordered_map<std::string, CounterStyleRule> counter_styles;
    void settle_counter_styles(std::vector<int> const& place)
    {
        std::unordered_map<std::string, std::pair<int, int>> standing;
        for (CounterStyleEntry& entry : counter_styles_read) {
            int const at = place.empty() ? 0 : place[static_cast<std::size_t>(entry.layer)];
            auto const found = standing.find(entry.rule.name);
            if (found != standing.end() && (found->second.first > at || (found->second.first == at && found->second.second > entry.order)))
                continue;
            standing[entry.rule.name] = { at, entry.order };
            counter_styles.insert_or_assign(entry.rule.name, std::move(entry.rule));
        }
        counter_styles_read.clear();
    }
    // The @position-try rules by name, their declarations those a rule of
    // its kind may hold (css-anchor-position-1 §4.3), as read; and the one of
    // each name that stands, the last in the strongest layer.
    struct PositionTryEntry {
        std::string name;
        std::vector<Declaration> declarations;
        int layer = 0;
        int order = 0;
    };
    std::vector<PositionTryEntry> position_tries_read;
    std::unordered_map<std::string, std::vector<Declaration>> position_tries;
    void settle_position_tries(std::vector<int> const& place)
    {
        std::unordered_map<std::string, std::pair<int, int>> standing;
        for (PositionTryEntry& entry : position_tries_read) {
            std::pair<int, int> const at { place.empty() ? 0 : place[static_cast<std::size_t>(entry.layer)], entry.order };
            auto const found = standing.find(entry.name);
            if (found != standing.end() && found->second > at)
                continue;
            standing[entry.name] = at;
            position_tries.insert_or_assign(entry.name, std::move(entry.declarations));
        }
        position_tries_read.clear();
    }
    std::shared_ptr<KeyframesRule const> find_keyframes(std::string const& name) const
    {
        auto const found = keyframes.find(name);
        if (found == keyframes.end())
            return nullptr;
        KeyframesEntry const* best = nullptr;
        for (KeyframesEntry const& entry : found->second) {
            if (!best || entry.layer > best->layer || (entry.layer == best->layer && entry.order > best->order))
                best = &entry;
        }
        return best ? best->rule : nullptr;
    }

    // The rule index: every complex selector filed under the id, else the
    // first class, else the type of its rightmost compound (by
    // dom::folded_name_hash, since quirks mode and HTML type names compare
    // without case), or under "universal" when it names none. An element
    // then tests only the selectors that could match it; a selector that
    // matches always has its rightmost compound satisfied, so it is always
    // among them. Two names with one hash share a list, which costs a test
    // and loses nothing. Of the names a compound has, the selector is filed
    // under the one the fewest selectors are filed under (an id, then the
    // classes in order, then the type, when two tie): a class nearly every
    // element of a page carries is named by many selectors, and filing them
    // all under it would have every element test them. A rightmost
    // compound that names none of the three is filed under its first
    // attribute's name, which the element must carry, else apart when it is
    // :root, which only the document's root element is; and one that holds
    // a pseudo-element that stays in the compound (::view-transition-old(),
    // ::-webkit-scrollbar) matches no element, so it is filed nowhere.
    struct Candidate {
        std::uint32_t rule;
        std::uint32_t selector;
        // Identifiers the selector's ancestor compounds require: a
        // descendant or child combinator to the right of a compound makes
        // it an ancestor of the subject (a sibling combinator does not).
        std::vector<std::uint32_t> ancestor_hashes;
    };

    static std::vector<std::uint32_t> ancestor_hashes_of(ComplexSelector const& selector)
    {
        std::vector<std::uint32_t> hashes;
        for (std::size_t i = 0; i + 1 < selector.compounds.size(); ++i) {
            Combinator const combinator = selector.combinators[i];
            if (combinator != Combinator::Descendant && combinator != Combinator::Child)
                continue;
            for (SimpleSelector const& simple : selector.compounds[i].simples) {
                if (simple.kind == SimpleSelector::Kind::Id)
                    hashes.push_back(dom::folded_name_hash('#', simple.name));
                else if (simple.kind == SimpleSelector::Kind::Class)
                    hashes.push_back(dom::folded_name_hash('.', simple.name));
                else if (simple.kind == SimpleSelector::Kind::Type)
                    hashes.push_back(dom::folded_name_hash('\0', simple.name));
            }
        }
        return hashes;
    }
    std::unordered_map<std::uint32_t, std::vector<Candidate>> by_id;
    std::unordered_map<std::uint32_t, std::vector<Candidate>> by_class;
    std::unordered_map<std::uint32_t, std::vector<Candidate>> by_type;
    std::unordered_map<std::uint32_t, std::vector<Candidate>> by_attribute;
    std::vector<Candidate> root_rules;
    std::vector<Candidate> universal;
    // The selectors that reach across a shadow boundary (css-scoping-1 §3,
    // css-shadow-parts-1), filed apart from the index: those whose subject
    // is the host of the tree the sheet is in, those that style what a
    // slot was assigned, and those that style a part of a shadow tree from
    // outside it. Each is asked of the elements it can be about and of no
    // others.
    std::vector<Candidate> host_rules;
    std::vector<Candidate> slotted_rules;
    std::vector<Candidate> part_rules;

    std::vector<Candidate>* crossing_list(ComplexSelector const& selector)
    {
        if (selector.pseudo_element == ComplexSelector::PseudoElement::Slotted)
            return &slotted_rules;
        if (selector.pseudo_element == ComplexSelector::PseudoElement::Part)
            return &part_rules;
        if (!selector.compounds.empty()) {
            for (SimpleSelector const& simple : selector.compounds.back().simples) {
                if (simple.pseudo == SimpleSelector::PseudoKind::Host || simple.pseudo == SimpleSelector::PseudoKind::HostContext)
                    return &host_rules;
            }
        }
        return nullptr;
    }

    // Whether a compound names the scoping root, itself or through an
    // :is() or a :where(): in a shadow tree's sheet that root can be the
    // tree's host, which the rule then styles from inside.
    static bool names_scoping_root(CompoundSelector const& compound)
    {
        for (SimpleSelector const& simple : compound.simples) {
            if (simple.pseudo == SimpleSelector::PseudoKind::ScopeRoot)
                return true;
            if ((simple.pseudo == SimpleSelector::PseudoKind::Is || simple.pseudo == SimpleSelector::PseudoKind::Where) && simple.argument) {
                for (ComplexSelector const& inner : simple.argument->selectors) {
                    if (!inner.compounds.empty() && names_scoping_root(inner.compounds.back()))
                        return true;
                }
            }
        }
        return false;
    }

    // The shadow trees' own rules (css-scoping-1 §3.1): a tree's sheets —
    // its style elements and the sheets its root adopted — apply inside it
    // and nowhere else, so each tree has a rule set of its own, compiled
    // when a resolution first meets the tree and kept by what the sheets
    // say: every instance of one component shares one set. `pass` moves
    // with each resolution, and once in each a tree's sheets are looked at
    // again — read only when one of them is another sheet or has changed.
    // These are the one part of a set that grows after it is made.
    struct ShadowScope {
        std::uint64_t checked = 0;
        bool read = false;
        std::vector<ShadowSheetMark> marks;
        RuleSet const* rules = nullptr; // nothing for a tree with no sheets
    };
    mutable std::unordered_map<dom::Node const*, ShadowScope> shadow_scopes;
    mutable std::unordered_map<std::uint64_t, std::unique_ptr<RuleSet>> scope_sets;
    mutable std::uint64_t pass = 0;
    // The cascades kept for elements to share (the document's set holds
    // them for its shadow trees' sets too: their rules live as long as it).
    mutable SharedStyles shared;
    RuleSet const* scope_rules(dom::ShadowRoot const& root) const;
    void take_invalidation_of(RuleSet const& scope);

    static std::string lowercased(std::string_view text)
    {
        std::string out;
        out.reserve(text.size());
        for (char const c : text)
            out += static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
        return out;
    }

    void build_index()
    {
        // How many rightmost compounds name each id, class and type.
        std::unordered_map<std::uint64_t, std::uint32_t> named;
        auto const name_key = [](int which, std::uint32_t hash) { return (static_cast<std::uint64_t>(which) << 32) | hash; };
        for (CompiledRule const& rule : rules) {
            for (ComplexSelector const& selector : rule.selectors->selectors) {
                if (selector.compounds.empty() || crossing_list(selector))
                    continue;
                for (SimpleSelector const& simple : selector.compounds.back().simples) {
                    if (simple.kind == SimpleSelector::Kind::Id)
                        ++named[name_key(0, dom::folded_name_hash('#', simple.name))];
                    else if (simple.kind == SimpleSelector::Kind::Class)
                        ++named[name_key(1, dom::folded_name_hash('.', simple.name))];
                    else if (simple.kind == SimpleSelector::Kind::Type)
                        ++named[name_key(2, dom::folded_name_hash('\0', simple.name))];
                }
            }
        }
        for (std::uint32_t r = 0; r < rules.size(); ++r) {
            std::vector<ComplexSelector> const& selectors = rules[r].selectors->selectors;
            for (std::uint32_t s = 0; s < selectors.size(); ++s) {
                if (std::vector<Candidate>* const apart = crossing_list(selectors[s])) {
                    apart->push_back(Candidate { r, s, ancestor_hashes_of(selectors[s]) });
                    note_uses(selectors[s]);
                    note_reach_of(selectors[s]);
                    continue;
                }
                // The name filed under: 0 an id, 1 a class, 2 a type; -1 none.
                int which = -1;
                std::uint32_t name_hash = 0;
                std::uint32_t fewest = 0;
                auto const offer = [&](int kind, std::uint32_t hash) {
                    std::uint32_t const count = named[name_key(kind, hash)];
                    if (which < 0 || count < fewest) {
                        which = kind;
                        name_hash = hash;
                        fewest = count;
                    }
                };
                std::string const* type = nullptr;
                std::string const* attribute = nullptr;
                bool root = false;
                bool matches_nothing = false;
                if (!selectors[s].compounds.empty()) {
                    std::vector<SimpleSelector> const& simples = selectors[s].compounds.back().simples;
                    for (SimpleSelector const& simple : simples) {
                        if (simple.kind == SimpleSelector::Kind::Id) {
                            offer(0, dom::folded_name_hash('#', simple.name));
                            break;
                        }
                    }
                    for (SimpleSelector const& simple : simples) {
                        if (simple.kind == SimpleSelector::Kind::Class)
                            offer(1, dom::folded_name_hash('.', simple.name));
                    }
                    for (SimpleSelector const& simple : simples) {
                        if (simple.kind == SimpleSelector::Kind::Type && !type) {
                            type = &simple.name;
                            offer(2, dom::folded_name_hash('\0', simple.name));
                        } else if (simple.kind == SimpleSelector::Kind::Attribute && !attribute)
                            attribute = &simple.attribute.name;
                        else if (simple.kind == SimpleSelector::Kind::PseudoClass && simple.pseudo == SimpleSelector::PseudoKind::Root)
                            root = true;
                        else if (simple.kind == SimpleSelector::Kind::PseudoElement)
                            matches_nothing = true;
                    }
                }
                Candidate const candidate { r, s, ancestor_hashes_of(selectors[s]) };
                // A scoped rule whose subject is its scoping root reaches
                // the host of the tree its sheet is in, when that is the root.
                if (rules[r].scope && !selectors[s].compounds.empty() && names_scoping_root(selectors[s].compounds.back()))
                    host_rules.push_back(candidate);
                if (matches_nothing) {
                    // Filed nowhere.
                } else if (which == 0)
                    by_id[name_hash].push_back(candidate);
                else if (which == 1)
                    by_class[name_hash].push_back(candidate);
                else if (which == 2)
                    by_type[name_hash].push_back(candidate);
                else if (attribute)
                    by_attribute[dom::folded_name_hash('\0', *attribute)].push_back(candidate);
                else if (root)
                    root_rules.push_back(candidate);
                else
                    universal.push_back(candidate);
                note_uses(selectors[s]);
                note_reach_of(selectors[s]);
            }
        }
        // What an @scope's boundaries test is tested on an element above
        // the one styled, or beside one: a change to it reaches everything
        // inside and after.
        std::unordered_set<ScopeRule const*> noted;
        for (CompiledRule const& rule : rules) {
            for (ScopeRule const* scope = rule.scope.get(); scope && noted.insert(scope).second; scope = scope->outer.get()) {
                for (SelectorList const* const list : { scope->start, scope->end }) {
                    if (!list)
                        continue;
                    for (ComplexSelector const& selector : list->selectors) {
                        note_uses(selector, false, false, false);
                        for (CompoundSelector const& compound : selector.compounds)
                            note_reach(compound, {}, true);
                    }
                }
            }
        }
        // States an ancestor's attribute decides: a change to it there
        // reaches everything inside.
        for (std::string const& key : ancestor_attributes)
            reach[key].any = true;
    }

    // The ancestor attributes some state pseudo-class reads (see build_index).
    std::unordered_set<std::string> ancestor_attributes;

    // What a change to an element's classes, id or attributes can reach
    // through the selectors, as the invalidation sets of other engines say
    // it: under each feature that some selector tests on an element other
    // than the one it styles (an ancestor, an earlier sibling), the one
    // feature each such selector's subject cannot match without, or any
    // element when the subject names none. Keys are ".class", "#id",
    // "[attribute" and a bare type name, lowercased.
    // A subject filed under a feature may need more of its compound's
    // features (other classes, an id, attributes, its type): `also` holds,
    // under such a key, the sets of further features one of which an element
    // must bear in full; a key in `subjects` with none there needs nothing
    // more. (A compound `.item.selected` filed under `.item` reaches no
    // `.item` without `.selected`, on a page where every element is an
    // `.item`.)
    struct Reach {
        bool any = false;
        std::unordered_set<std::string> subjects;
        std::unordered_map<std::string, std::vector<std::vector<std::string>>> also;

        void add(std::string const& subject, std::vector<std::string> const& more)
        {
            bool const fresh = subjects.insert(subject).second;
            if (more.empty()) {
                also.erase(subject);
                return;
            }
            if (fresh)
                also[subject].push_back(more);
            else if (auto const found = also.find(subject); found != also.end())
                found->second.push_back(more);
        }
        void take(Reach const& other)
        {
            any = any || other.any;
            for (std::string const& subject : other.subjects) {
                auto const more = other.also.find(subject);
                if (more == other.also.end()) {
                    add(subject, {});
                    continue;
                }
                for (std::vector<std::string> const& each : more->second)
                    add(subject, each);
            }
        }
    };
    std::unordered_map<std::string, Reach> reach;
    // The features some selector tests on an earlier sibling: a change to
    // one reaches the siblings after the element and everything in them.
    std::unordered_set<std::string> reach_siblings;

    // The feature a state pseudo-class tests, as a key: the state's own name
    // for what the document or a control holds, the attribute for what an
    // attribute decides. A pair that answers one question shares a key.
    static std::string_view state_key(SimpleSelector::PseudoKind kind)
    {
        using K = SimpleSelector::PseudoKind;
        switch (kind) {
        case K::Hover: return ":hover";
        case K::Active: return ":active";
        case K::Focus: return ":focus";
        case K::FocusWithin: return ":focus-within";
        case K::FocusVisible: return ":focus-visible";
        case K::Target: return ":target";
        case K::Fullscreen: return ":fullscreen";
        case K::Checked: return ":checked";
        case K::Indeterminate: return ":indeterminate";
        case K::Default: return ":default";
        case K::Disabled:
        case K::Enabled: return ":disabled";
        case K::Required:
        case K::Optional: return "[required";
        case K::ReadOnly:
        case K::ReadWrite: return ":read-write";
        case K::PlaceholderShown: return ":placeholder-shown";
        case K::Valid:
        case K::Invalid: return ":valid";
        case K::InRange:
        case K::OutOfRange: return ":in-range";
        case K::Open: return "[open";
        case K::Defined: return ":defined";
        case K::PopoverOpen: return ":popover-open";
        case K::Modal: return ":modal";
        case K::Lang: return "[lang";
        case K::Dir: return "[dir";
        default: return {};
        }
    }
    // The state keys an element's own state answers, and the kind each is
    // asked as: what selector_features lists for an element that is in it.
    static constexpr std::pair<std::string_view, SimpleSelector::PseudoKind> element_states[] = {
        { ":hover", SimpleSelector::PseudoKind::Hover },
        { ":active", SimpleSelector::PseudoKind::Active },
        { ":focus", SimpleSelector::PseudoKind::Focus },
        { ":focus-within", SimpleSelector::PseudoKind::FocusWithin },
        { ":focus-visible", SimpleSelector::PseudoKind::FocusVisible },
        { ":target", SimpleSelector::PseudoKind::Target },
        { ":fullscreen", SimpleSelector::PseudoKind::Fullscreen },
        { ":checked", SimpleSelector::PseudoKind::Checked },
        { ":indeterminate", SimpleSelector::PseudoKind::Indeterminate },
        { ":default", SimpleSelector::PseudoKind::Default },
        { ":disabled", SimpleSelector::PseudoKind::Disabled },
        { ":read-write", SimpleSelector::PseudoKind::ReadWrite },
        { ":placeholder-shown", SimpleSelector::PseudoKind::PlaceholderShown },
        { ":valid", SimpleSelector::PseudoKind::Valid },
        { ":in-range", SimpleSelector::PseudoKind::InRange },
        { ":defined", SimpleSelector::PseudoKind::Defined },
        { ":popover-open", SimpleSelector::PseudoKind::PopoverOpen },
        { ":modal", SimpleSelector::PseudoKind::Modal },
    };

    // A simple selector's feature, when it tests one an element can change.
    static std::string feature_key(SimpleSelector const& simple)
    {
        switch (simple.kind) {
        case SimpleSelector::Kind::Class:
            return "." + lowercased(simple.name);
        case SimpleSelector::Kind::Id:
            return "#" + lowercased(simple.name);
        case SimpleSelector::Kind::Attribute:
            return "[" + lowercased(simple.attribute.name);
        case SimpleSelector::Kind::PseudoClass:
            if (simple.pseudo == SimpleSelector::PseudoKind::AnyLink || simple.pseudo == SimpleSelector::PseudoKind::Link)
                return "[href";
            if (std::string_view const key = state_key(simple.pseudo); !key.empty())
                return std::string(key);
            return {};
        case SimpleSelector::Kind::Universal:
        case SimpleSelector::Kind::Type:
        case SimpleSelector::Kind::PseudoElement:
            return {};
        }
        return {};
    }

    // The feature a subject compound cannot match without, the most telling
    // first; empty when it names none, and any element may match it.
    static std::string subject_key(CompoundSelector const& compound)
    {
        std::string by_class;
        std::string by_attribute;
        std::string by_type;
        for (SimpleSelector const& simple : compound.simples) {
            if (simple.kind == SimpleSelector::Kind::Id)
                return "#" + lowercased(simple.name);
            if (simple.kind == SimpleSelector::Kind::Class && by_class.empty())
                by_class = "." + lowercased(simple.name);
            else if (simple.kind == SimpleSelector::Kind::Attribute && by_attribute.empty())
                by_attribute = "[" + lowercased(simple.attribute.name);
            else if (simple.kind == SimpleSelector::Kind::Type && by_type.empty())
                by_type = lowercased(simple.name);
        }
        if (!by_class.empty())
            return by_class;
        return by_attribute.empty() ? by_type : by_attribute;
    }

    void note_reach_of(ComplexSelector const& selector)
    {
        if (selector.compounds.empty())
            return;
        noting = &selector;
        // A ::slotted() or ::part() rule's last compound is the slot or the
        // host, not what the rule styles: what it styles is anything below.
        bool const styles_across = selector.pseudo_element == ComplexSelector::PseudoElement::Slotted
            || selector.pseudo_element == ComplexSelector::PseudoElement::Part;
        std::string const subject = styles_across ? std::string() : subject_key(selector.compounds.back());
        noting_more = styles_across ? std::vector<std::string>() : more_keys(selector.compounds.back(), subject);
        if (styles_across)
            note_reach(selector.compounds.back(), subject, false);
        // What :host-context() names is tested on the host or anything
        // above it: a change to one of those reaches everything inside.
        for (CompoundSelector const& compound : selector.compounds) {
            for (SimpleSelector const& simple : compound.simples) {
                if (simple.pseudo != SimpleSelector::PseudoKind::HostContext || !simple.argument)
                    continue;
                for (ComplexSelector const& inner : simple.argument->selectors) {
                    for (CompoundSelector const& named : inner.compounds)
                        note_reach(named, {}, false);
                }
            }
        }
        for (std::size_t i = 0; i + 1 < selector.compounds.size(); ++i) {
            bool sibling = false;
            for (std::size_t j = i; j < selector.combinators.size(); ++j)
                sibling = sibling || selector.combinators[j] == Combinator::NextSibling
                    || selector.combinators[j] == Combinator::SubsequentSibling;
            note_reach(selector.compounds[i], subject, sibling);
        }
        note_subject_arguments(selector.compounds.back(), subject);
        noting = nullptr;
    }

    // A compound tested on another element than the subject: its features
    // reach `subject`, and the siblings too when a sibling combinator lies
    // between. An argument's subject is tested where the compound is; its
    // other compounds on elements above that one or before one of those,
    // which is above the subject or before an element above it: they reach
    // the subject too, by + and ~ as well (`.x:is(.group:hover *)`). A
    // :has() argument's are tested below or after its anchor, and reach any
    // element (what a change there turns is the restyle's to find,
    // Updater::find_inside_readers).
    void note_reach(CompoundSelector const& compound, std::string const& subject, bool sibling)
    {
        for (SimpleSelector const& simple : compound.simples) {
            if (std::string const key = feature_key(simple); !key.empty()) {
                Reach& entry = reach[key];
                if (subject.empty()) {
                    if (!entry.any && restyle_traced())
                        std::cerr << "restyle uses: " + key + " reaches any by " + (noting ? sketch(*noting) : std::string("?")) + "\n";
                    entry.any = true;
                } else
                    entry.add(subject, noting_more);
                if (sibling)
                    reach_siblings.insert(key);
            }
            if (!simple.argument)
                continue;
            bool const has = simple.pseudo == SimpleSelector::PseudoKind::Has;
            for (ComplexSelector const& inner : simple.argument->selectors) {
                if (inner.compounds.empty())
                    continue;
                note_reach(inner.compounds.back(), subject, sibling);
                for (std::size_t i = 0; i + 1 < inner.compounds.size(); ++i)
                    note_reach(inner.compounds[i], has ? std::string() : subject, has || sibling || beside_after(inner, i));
            }
        }
    }

    // The subject's own arguments: their subjects are the element itself,
    // which is computed again whenever it changes; their other compounds
    // are tested elsewhere, and reach the subject as note_reach says.
    void note_subject_arguments(CompoundSelector const& compound, std::string const& subject)
    {
        for (SimpleSelector const& simple : compound.simples) {
            if (!simple.argument)
                continue;
            bool const has = simple.pseudo == SimpleSelector::PseudoKind::Has;
            for (ComplexSelector const& inner : simple.argument->selectors) {
                if (inner.compounds.empty())
                    continue;
                note_subject_arguments(inner.compounds.back(), subject);
                for (std::size_t i = 0; i + 1 < inner.compounds.size(); ++i)
                    note_reach(inner.compounds[i], has ? std::string() : subject, has || beside_after(inner, i));
            }
        }
    }
    // Whether a + or ~ follows compound `i` of a selector: what it is
    // tested on is then before an element of the chain among its siblings.
    static bool beside_after(ComplexSelector const& selector, std::size_t i)
    {
        for (std::size_t j = i; j < selector.combinators.size(); ++j) {
            if (selector.combinators[j] == Combinator::NextSibling || selector.combinators[j] == Combinator::SubsequentSibling)
                return true;
        }
        return false;
    }
    // The selector being noted, for a trace; and the features of its
    // subject's compound beside the one it is filed under (Reach::also).
    ComplexSelector const* noting = nullptr;
    std::vector<std::string> noting_more;

    // A compound's features that do not change while it matches nothing
    // else (classes, an id, attributes, a type), but for `primary`: what
    // an element must bear besides to match it.
    static std::vector<std::string> more_keys(CompoundSelector const& compound, std::string const& primary)
    {
        std::vector<std::string> more;
        for (SimpleSelector const& simple : compound.simples) {
            std::string key;
            if (simple.kind == SimpleSelector::Kind::Class || simple.kind == SimpleSelector::Kind::Id
                || simple.kind == SimpleSelector::Kind::Attribute)
                key = feature_key(simple);
            else if (simple.kind == SimpleSelector::Kind::Type)
                key = lowercased(simple.name);
            if (!key.empty() && key != primary && std::find(more.begin(), more.end(), key) == more.end())
                more.push_back(std::move(key));
        }
        return more;
    }


    // What the set's selectors read beyond the element and its ancestors,
    // down through every selector argument. `subject` says the selector's
    // last compound names the element being styled (a rule's own, or an
    // :is/:not/:where in that compound); `in_has`, that it is the argument
    // of a :has(), relative to the element that :has() is tested on; `top`,
    // that it is a rule's own selector and no argument.
    StyleUses uses;
    // The compounds a :has() is tested in above a rule's subject (in the
    // prepared sheets the set keeps): an element they match but for the
    // :has() itself, with a change inside it, may have turned its answer,
    // and everything in it is computed again.
    std::vector<CompoundSelector const*> has_anchors;
    std::unordered_set<CompoundSelector const*> has_anchor_set;
    // Anchors named above the compound their :has() is tested on (`.box
    // :has(.on) p`): the :has() answers for elements inside them, so a
    // change inside one always computes its subtree again.
    std::unordered_set<CompoundSelector const*> has_anchors_above;
    // What the anchors are tested for, but the :has() (all their test reads):
    // the rules a component writes once per case — the same anchor with a
    // :has() for each — are one anchor, not one each.
    std::map<std::string, CompoundSelector const*> has_anchor_keys;
    // What each kept anchor's :has() turning reaches below it: the subjects
    // of the selectors it anchors (`.a:has(.x) .b .c` reaches `.c`), or any
    // element when one names none or is not a rule's own selector. The
    // invalidation set other engines keep for :has(); the subjects alone
    // are computed again, not everything the anchor holds.
    std::unordered_map<CompoundSelector const*, Reach> has_anchor_reach;
    // What the compounds of :has() arguments read, for whether a change can
    // turn a :has() at all (Updater::may_turn_has): the features they test
    // (keys as in `reach`, and bare type names in `types`); whether one can
    // match an element that bears none of those (`*`, `:not(.x)`); whether
    // they read places or siblings, or emptiness; and whether they read
    // anything else, which any change may turn.
    struct HasReads {
        std::unordered_set<std::string> keys;
        bool types = false;
        bool unkeyed = false;
        bool places = false;
        bool text = false;
        bool other = false;
    } has_reads;

    // Notes what one selector inside a :has() argument reads (its own
    // compounds; those of its arguments are noted as note_uses comes to
    // them). `relative`: it is the argument itself, whose first compound
    // stands for the anchor.
    void note_has_reads(ComplexSelector const& selector, bool relative)
    {
        using K = SimpleSelector::PseudoKind;
        for (Combinator const combinator : selector.combinators) {
            if (combinator == Combinator::NextSibling || combinator == Combinator::SubsequentSibling)
                has_reads.places = true;
        }
        for (std::size_t c = 0; c < selector.compounds.size(); ++c) {
            CompoundSelector const& compound = selector.compounds[c];
            if (relative && c == 0 && compound.simples.size() == 1 && compound.simples.front().pseudo == K::Scope)
                continue;
            bool keyed = false;
            for (SimpleSelector const& simple : compound.simples) {
                switch (simple.kind) {
                case SimpleSelector::Kind::Universal:
                    break;
                case SimpleSelector::Kind::Type:
                    has_reads.keys.insert(lowercased(simple.name));
                    has_reads.types = true;
                    keyed = true;
                    break;
                case SimpleSelector::Kind::Class:
                case SimpleSelector::Kind::Id:
                case SimpleSelector::Kind::Attribute:
                    has_reads.keys.insert(feature_key(simple));
                    keyed = true;
                    break;
                case SimpleSelector::Kind::PseudoElement:
                    has_reads.other = true;
                    break;
                case SimpleSelector::Kind::PseudoClass:
                    switch (simple.pseudo) {
                    case K::Is: case K::Where: case K::Not: case K::Has: case K::Scope: case K::NeverMatches:
                        break;
                    case K::FirstChild: case K::LastChild: case K::OnlyChild: case K::FirstOfType: case K::LastOfType:
                    case K::OnlyOfType: case K::NthChild: case K::NthLastChild: case K::NthOfType: case K::NthLastOfType:
                        has_reads.places = true;
                        break;
                    case K::Empty:
                        has_reads.text = true;
                        break;
                    case K::Dir: case K::Lang:
                        has_reads.other = true;
                        break;
                    // The other side of a pair filed under one key: an
                    // element in it lists none, so the compound can match
                    // one that bears no key. :invalid and :out-of-range
                    // also turn where neither side applied before (a
                    // control no longer disabled, a new type), which no
                    // listed feature shows.
                    case K::Invalid: case K::OutOfRange:
                        has_reads.other = true;
                        break;
                    case K::Enabled: case K::Optional: case K::ReadOnly:
                        has_reads.keys.insert(feature_key(simple));
                        break;
                    default:
                        if (std::string key = feature_key(simple); !key.empty() && key != "[dir" && key != "[lang") {
                            has_reads.keys.insert(std::move(key));
                            keyed = true;
                        } else {
                            has_reads.other = true;
                        }
                        break;
                    }
                    break;
                }
            }
            if (!keyed)
                has_reads.unkeyed = true;
        }
    }
    // The anchors filed by one thing an element must have to match one (an
    // id, a class, its name, lowercased), so a restyle tests an element
    // only against the anchors it could be; those that require none of
    // these are tested on every ancestor of every change, and only they
    // are bounded.
    std::unordered_map<std::string, std::vector<CompoundSelector const*>> has_anchors_filed;
    std::vector<CompoundSelector const*> has_anchors_unfiled;
    static constexpr std::size_t max_unfiled_has_anchors = 64;

    // What an anchor is filed under: its id, else a class, else its name.
    static std::optional<std::string> anchor_file(CompoundSelector const& compound)
    {
        std::optional<std::string> by_class;
        std::optional<std::string> by_type;
        for (SimpleSelector const& simple : compound.simples) {
            if (simple.kind == SimpleSelector::Kind::Id)
                return "#" + lowercased(simple.name);
            if (simple.kind == SimpleSelector::Kind::Class && !by_class)
                by_class = "." + lowercased(simple.name);
            else if (simple.kind == SimpleSelector::Kind::Type && !by_type)
                by_type = "t" + lowercased(simple.name);
        }
        return by_class ? by_class : by_type;
    }

    // Keeps an anchor once (by its test, or itself when that is not plain);
    // false when it cannot be kept, which leaves its :has() unbounded.
    CompoundSelector const* keep_has_anchor(CompoundSelector const& anchor)
    {
        std::optional<std::string> key = anchor_key(anchor);
        // One that names nothing is kept by itself: its :has() is all it tests.
        if (key && key->empty())
            key.reset();
        if (key) {
            if (auto const found = has_anchor_keys.find(*key); found != has_anchor_keys.end())
                return found->second;
        } else if (has_anchor_set.contains(&anchor)) {
            return &anchor;
        }
        std::optional<std::string> const file = anchor_file(anchor);
        if (!file && has_anchors_unfiled.size() >= max_unfiled_has_anchors)
            return nullptr;
        has_anchors.push_back(&anchor);
        has_anchor_set.insert(&anchor);
        if (key)
            has_anchor_keys.emplace(*key, &anchor);
        if (file)
            has_anchors_filed[*file].push_back(&anchor);
        else
            has_anchors_unfiled.push_back(&anchor);
        return &anchor;
    }

    // The anchor's test as text, for the simple selectors that are plain
    // (names, attributes, pseudo-classes without a selector argument);
    // nothing for one that is not, which is then kept by itself.
    static std::optional<std::string> anchor_key(CompoundSelector const& compound)
    {
        std::string key;
        for (SimpleSelector const& simple : compound.simples) {
            if (contains_has(simple))
                continue;
            switch (simple.kind) {
            case SimpleSelector::Kind::Universal:
                key += "*";
                break;
            case SimpleSelector::Kind::Type:
                key += "t" + simple.name;
                break;
            case SimpleSelector::Kind::Class:
                key += "." + simple.name;
                break;
            case SimpleSelector::Kind::Id:
                key += "#" + simple.name;
                break;
            case SimpleSelector::Kind::Attribute:
                key += "[" + simple.attribute.name + "|" + std::to_string(static_cast<int>(simple.attribute.match)) + "|"
                    + simple.attribute.value + (simple.attribute.case_insensitive ? "|i]" : simple.attribute.case_sensitive ? "|s]" : "]");
                break;
            case SimpleSelector::Kind::PseudoClass:
                if (simple.argument || !simple.languages.empty())
                    return std::nullopt;
                key += ":" + std::to_string(static_cast<int>(simple.pseudo)) + "(" + std::to_string(simple.nth_a) + ","
                    + std::to_string(simple.nth_b) + ")";
                break;
            case SimpleSelector::Kind::PseudoElement:
                return std::nullopt;
            }
            key += " ";
        }
        return key;
    }

    // Whether compound `c` can anchor a :has() at all: in a rule's own
    // selector, always; in the argument of an :is(), :not() or :where()
    // (`:is(.box:has(.on) .row)`, the shape nesting and CSS modules write),
    // when a descendant or child combinator comes next — what the argument
    // matches is then inside the anchor, and so is whatever the selector
    // around it goes on to from there.
    static bool anchor_holds(ComplexSelector const& selector, std::size_t c, bool top)
    {
        if (top)
            return true;
        return c < selector.combinators.size()
            && (selector.combinators[c] == Combinator::Descendant || selector.combinators[c] == Combinator::Child);
    }

    // Whether a :has() in compound `c` of a rule's own selector, above the
    // subject, is bounded by its anchor; noted when it is. The :has() may
    // stand in the compound itself or on the subject of an :is(), :not() or
    // :where() there (`.box:not(:has(.on)) p`): either way it is tested on
    // the anchor. What the rest of the selector reaches from the anchor is
    // inside it when a descendant or child combinator comes first (siblings
    // further on are inside it too), and the elements after it among its
    // siblings, and inside those, when a + or ~ does (`li:has(.on) + p`).
    bool note_has_anchor(ComplexSelector const& selector, std::size_t c, bool top)
    {
        bool beside = c < selector.combinators.size()
            && (selector.combinators[c] == Combinator::NextSibling || selector.combinators[c] == Combinator::SubsequentSibling);
        auto const names_something = [](CompoundSelector const& compound) {
            return std::any_of(compound.simples.begin(), compound.simples.end(),
                [](SimpleSelector const& simple) { return !contains_has(simple); });
        };
        // An anchor that is any element is every ancestor of every change —
        // unless an element above it is named (`.field :has(.on) p`): what
        // the :has() is tested on is then inside that element, and so is
        // everything the rest of the selector reaches from there (siblings
        // of something inside it are inside it), so that element anchors it.
        // With none named above, the compound itself anchors it, matching
        // every element: the restyle then computes an ancestor's subtree
        // again only when the :has() answers for it turned (Updater::has_turned).
        bool const beside_here = beside;
        std::size_t at = c;
        while (!names_something(selector.compounds[at])) {
            if (at == 0
                || (selector.combinators[at - 1] != Combinator::Descendant && selector.combinators[at - 1] != Combinator::Child)) {
                at = c;
                beside = beside_here;
                break;
            }
            --at;
            beside = false;
        }
        CompoundSelector const* const kept = keep_has_anchor(selector.compounds[at]);
        if (kept == nullptr)
            return false;
        if (at != c)
            has_anchors_above.insert(kept);
        if (beside)
            uses.has_anchor_siblings = true;
        // What its turning reaches below it: a rule's own subject, by the
        // feature it cannot match without; any element otherwise (an
        // argument's selector, a subject that names nothing, a ::slotted or
        // ::part rule, which styles across).
        Reach& reaches = has_anchor_reach[kept];
        bool const styles_across = selector.pseudo_element == ComplexSelector::PseudoElement::Slotted
            || selector.pseudo_element == ComplexSelector::PseudoElement::Part;
        std::string const subject = top && !styles_across ? subject_key(selector.compounds.back()) : std::string();
        if (subject.empty())
            reaches.any = true;
        else
            reaches.subjects.insert(subject);
        return true;
    }

    // A compound that reads its place among its siblings, or a sibling
    // beside it, turns the match of the compound its run of + and ~ ends
    // on: the child of the parent whose children changed. When that is not
    // the subject, what is inside the child reads it. `subject`: the
    // selector's last compound is the element styled; `outer`: for an
    // argument, the compound it is tested in; `relative`: the selector is
    // the argument of a :has() itself.
    void note_places_reach(ComplexSelector const& selector, bool subject, bool in_has, CompoundSelector const* outer, bool relative)
    {
        if (selector.compounds.empty())
            return;
        auto const beside = [&](std::size_t i) {
            return i < selector.combinators.size()
                && (selector.combinators[i] == Combinator::NextSibling || selector.combinators[i] == Combinator::SubsequentSibling);
        };
        auto const positional = [](CompoundSelector const& compound) {
            using K = SimpleSelector::PseudoKind;
            for (SimpleSelector const& simple : compound.simples) {
                switch (simple.pseudo) {
                case K::FirstChild: case K::LastChild: case K::OnlyChild: case K::FirstOfType: case K::LastOfType:
                case K::OnlyOfType: case K::NthOfType: case K::NthLastOfType: case K::NthChild: case K::NthLastChild:
                    return true;
                default:
                    break;
                }
            }
            return false;
        };
        std::size_t const last = selector.compounds.size() - 1;
        for (std::size_t c = 0; c <= last; ++c) {
            if (!((c > 0 && beside(c - 1)) || beside(c) || positional(selector.compounds[c])))
                continue;
            std::size_t end = c;
            while (beside(end))
                ++end;
            // Inside :has(), a run that ends on the argument's own subject
            // (`:has(+ .next)`, `:has(.a + .b)`) is tested on the elements
            // the :has() looks at: a change to their places or siblings
            // turns only the answer of an anchor above the change or before
            // one of those among its siblings, which the restyle finds
            // (Updater::find_inside_readers). Any other run inside it, or
            // one in an argument within it, reaches any child.
            if (in_has) {
                if (relative && end == last)
                    continue;
                uses.places_reach_any = true;
                trace_wide_reach("places-reach-any (in :has())", selector);
                return;
            }
            // Ending on the selector's last compound: the element styled,
            // or, for an argument, the element the compound holding it is
            // tested on.
            if (end == last && subject)
                continue;
            std::string key = end != last ? subject_key(selector.compounds[end]) : outer ? subject_key(*outer) : std::string();
            if (key.empty()) {
                uses.places_reach_any = true;
                trace_wide_reach("places-reach-any", selector);
            } else {
                uses.places_reach.insert(std::move(key));
            }
        }
    }

    // A place read far along the siblings by compound `c` of a selector:
    // the children it reaches are the ones that compound can match, by its
    // feature, and the ones a run of + and ~ after it ends on, which follow
    // whichever child's place moved however far off it stands
    // (`p:nth-child(3) + .x`); for an argument's last compound, which is
    // tested where the argument is, by the feature of `outer` when it names
    // none of its own.
    void note_places_read(bool& any, std::unordered_set<std::string>& keys, ComplexSelector const& selector, std::size_t c,
        CompoundSelector const* outer)
    {
        std::size_t end = c;
        while (end < selector.combinators.size()
            && (selector.combinators[end] == Combinator::NextSibling || selector.combinators[end] == Combinator::SubsequentSibling))
            ++end;
        for (std::size_t const at : { c, end }) {
            std::string key = subject_key(selector.compounds[at]);
            if (key.empty() && outer && at + 1 == selector.compounds.size())
                key = subject_key(*outer);
            if (key.empty())
                any = true;
            else
                keys.insert(std::move(key));
        }
    }

    // `anchored`: the selector is the argument of an :is(), :not() or
    // :where() in a compound noted as an anchor, so a :has() on its subject
    // is tested on the anchor.
    void note_uses(ComplexSelector const& selector, bool subject = true, bool in_has = false, bool top = true, bool relative = false,
        bool anchored = false, CompoundSelector const* outer = nullptr)
    {
        if (selector.pseudo_element == ComplexSelector::PseudoElement::FirstLetter
            || selector.pseudo_element == ComplexSelector::PseudoElement::FirstLine)
            uses.first_letter = true; // both are handed down the same way
        note_places_reach(selector, subject, in_has, outer, relative);
        if (in_has) {
            note_has_reads(selector, relative);
            if (relative && restyle_traced())
                trace_wide_reach("has argument", selector);
        }
        for (std::size_t i = 0; i < selector.combinators.size(); ++i) {
            Combinator const combinator = selector.combinators[i];
            if (combinator == Combinator::NextSibling || combinator == Combinator::SubsequentSibling) {
                uses.sibling_combinators = true;
                // How far on this run of + and ~ reaches from where it starts:
                // as many elements as it has +, or with a ~ every one after
                // that the compound it ends on can match.
                if (i == 0 || (selector.combinators[i - 1] != Combinator::NextSibling && selector.combinators[i - 1] != Combinator::SubsequentSibling)) {
                    std::size_t steps = 0;
                    bool every = false;
                    std::size_t end = i;
                    for (; end < selector.combinators.size(); ++end) {
                        if (selector.combinators[end] == Combinator::NextSibling)
                            ++steps;
                        else if (selector.combinators[end] == Combinator::SubsequentSibling)
                            every = true;
                        else
                            break;
                    }
                    if (every)
                        note_places_read(uses.places_forward_any, uses.places_forward, selector, end, outer);
                    else
                        uses.sibling_reach = static_cast<std::uint8_t>(std::min<std::size_t>(std::max<std::size_t>(uses.sibling_reach, steps), 254));
                }
                // The sibling it reaches is not the subject: what is inside
                // that sibling reads it too (`h1 + div span`).
                if (!subject || in_has || i + 2 != selector.compounds.size())
                    uses.siblings_above = true;
                // A :has() argument that starts beside the element (+ or ~
                // first): a change in a later sibling, or inside one, turns
                // the answer. Siblings further on are inside the element, as
                // what they follow is.
                if (relative && i == 0) {
                    uses.has_siblings = true;
                    std::size_t steps = 0;
                    bool every = false;
                    for (std::size_t j = 0; j < selector.combinators.size(); ++j) {
                        if (selector.combinators[j] == Combinator::NextSibling)
                            ++steps;
                        else if (selector.combinators[j] == Combinator::SubsequentSibling)
                            every = true;
                        else
                            break;
                    }
                    std::uint8_t const back = every || steps >= StyleUses::every_sibling
                        ? StyleUses::every_sibling
                        : static_cast<std::uint8_t>(steps);
                    uses.has_sibling_reach = std::max(uses.has_sibling_reach, back);
                }
            }
        }
        for (std::size_t c = 0; c < selector.compounds.size(); ++c) {
            CompoundSelector const& compound = selector.compounds[c];
            bool const subject_compound = subject && c + 1 == selector.compounds.size();
            for (SimpleSelector const& simple : compound.simples) {
                switch (simple.pseudo) {
                case SimpleSelector::PseudoKind::FirstChild:
                case SimpleSelector::PseudoKind::LastChild:
                case SimpleSelector::PseudoKind::OnlyChild:
                case SimpleSelector::PseudoKind::FirstOfType:
                case SimpleSelector::PseudoKind::LastOfType:
                case SimpleSelector::PseudoKind::OnlyOfType:
                case SimpleSelector::PseudoKind::NthOfType:
                case SimpleSelector::PseudoKind::NthLastOfType:
                    uses.positional = true;
                    // An element of a type before or after may stand far off.
                    if (simple.pseudo == SimpleSelector::PseudoKind::FirstOfType || simple.pseudo == SimpleSelector::PseudoKind::OnlyOfType
                        || simple.pseudo == SimpleSelector::PseudoKind::NthOfType)
                        note_places_read(uses.places_forward_any, uses.places_forward, selector, c, outer);
                    if (simple.pseudo == SimpleSelector::PseudoKind::LastOfType || simple.pseudo == SimpleSelector::PseudoKind::OnlyOfType
                        || simple.pseudo == SimpleSelector::PseudoKind::NthLastOfType)
                        note_places_read(uses.places_backward_any, uses.places_backward, selector, c, outer);
                    if (!subject_compound || in_has)
                        uses.positional_above = true;
                    break;
                case SimpleSelector::PseudoKind::NthChild:
                case SimpleSelector::PseudoKind::NthLastChild:
                    uses.positional = true;
                    if (simple.pseudo == SimpleSelector::PseudoKind::NthChild)
                        note_places_read(uses.places_forward_any, uses.places_forward, selector, c, outer);
                    else
                        note_places_read(uses.places_backward_any, uses.places_backward, selector, c, outer);
                    if (!subject_compound || in_has)
                        uses.positional_above = true;
                    if (simple.argument) {
                        uses.nth_of = true;
                        if (reads_inside(*simple.argument))
                            uses.nth_of_reads_inside = true;
                    }
                    break;
                case SimpleSelector::PseudoKind::Empty:
                    uses.empty = true;
                    if (!subject_compound || in_has) {
                        uses.empty_above = true;
                        // The element whose emptiness turns: this compound's,
                        // or the one an argument is tested on.
                        std::string key = in_has ? std::string()
                            : c + 1 < selector.compounds.size() || !outer ? subject_key(compound)
                                                                         : subject_key(*outer);
                        if (key.empty())
                            uses.empty_reach_any = true;
                        else
                            uses.empty_reach.insert(std::move(key));
                    }
                    break;
                case SimpleSelector::PseudoKind::Has:
                    // Tested on the subject with descendants in its argument,
                    // a :has() can only be turned by a change inside the
                    // element: the restyle computes the changed elements'
                    // ancestors again. Tested above the subject, on an anchor
                    // its own selectors name, the anchor's subtree is computed
                    // again as well. Anywhere else it reaches further.
                    uses.has = true;
                    if (in_has
                        || (!subject_compound && !(anchored && c + 1 == selector.compounds.size())
                            && !(anchor_holds(selector, c, top) && note_has_anchor(selector, c, top))))
                        uses.has_beyond_ancestors = true;
                    break;
                case SimpleSelector::PseudoKind::Disabled:
                case SimpleSelector::PseudoKind::Enabled:
                    // A fieldset above disables what it holds.
                    ancestor_attributes.insert("[disabled");
                    break;
                case SimpleSelector::PseudoKind::Lang:
                    ancestor_attributes.insert("[lang");
                    break;
                case SimpleSelector::PseudoKind::Dir:
                    uses.directions = true;
                    ancestor_attributes.insert("[dir");
                    break;
                case SimpleSelector::PseudoKind::ReadOnly:
                case SimpleSelector::PseudoKind::ReadWrite:
                    ancestor_attributes.insert("[contenteditable");
                    break;
                case SimpleSelector::PseudoKind::Hover:
                case SimpleSelector::PseudoKind::Active:
                    uses.pointer_states = true;
                    break;
                case SimpleSelector::PseudoKind::Focus:
                case SimpleSelector::PseudoKind::FocusWithin:
                case SimpleSelector::PseudoKind::FocusVisible:
                case SimpleSelector::PseudoKind::Target:
                case SimpleSelector::PseudoKind::Fullscreen:
                case SimpleSelector::PseudoKind::Checked:
                case SimpleSelector::PseudoKind::Indeterminate:
                case SimpleSelector::PseudoKind::Default:
                    break;
                case SimpleSelector::PseudoKind::PlaceholderShown:
                case SimpleSelector::PseudoKind::Valid:
                case SimpleSelector::PseudoKind::Invalid:
                case SimpleSelector::PseudoKind::InRange:
                case SimpleSelector::PseudoKind::OutOfRange:
                    uses.control_values = true;
                    break;
                case SimpleSelector::PseudoKind::Required:
                case SimpleSelector::PseudoKind::Optional:
                case SimpleSelector::PseudoKind::Open:
                case SimpleSelector::PseudoKind::Defined:
                case SimpleSelector::PseudoKind::PopoverOpen:
                case SimpleSelector::PseudoKind::Modal:
                case SimpleSelector::PseudoKind::BareDetails:
                case SimpleSelector::PseudoKind::None:
                case SimpleSelector::PseudoKind::Root:
                case SimpleSelector::PseudoKind::AnyLink:
                case SimpleSelector::PseudoKind::Link:
                case SimpleSelector::PseudoKind::Scope:
                case SimpleSelector::PseudoKind::ScopeRoot:
                case SimpleSelector::PseudoKind::Not:
                case SimpleSelector::PseudoKind::Is:
                case SimpleSelector::PseudoKind::Where:
                case SimpleSelector::PseudoKind::Host:
                case SimpleSelector::PseudoKind::State:
                case SimpleSelector::PseudoKind::HostContext:
                case SimpleSelector::PseudoKind::NeverMatches:
                    break;
                }
                if (simple.argument) {
                    bool const into_has = simple.pseudo == SimpleSelector::PseudoKind::Has;
                    bool const matches_any = simple.pseudo == SimpleSelector::PseudoKind::Is
                        || simple.pseudo == SimpleSelector::PseudoKind::Not || simple.pseudo == SimpleSelector::PseudoKind::Where;
                    bool const anchors = matches_any && anchor_holds(selector, c, top) && !subject_compound && contains_has(simple)
                        && note_has_anchor(selector, c, top);
                    for (ComplexSelector const& inner : simple.argument->selectors)
                        note_uses(inner, subject_compound && !into_has, in_has || into_has, false, into_has, anchors,
                            outer ? outer : &compound);
                }
            }
        }
    }

    // The set's state, as StyleSet::generation tells it.
    std::uint64_t generation = next_generation();
    static std::uint64_t next_generation()
    {
        static std::atomic<std::uint64_t> counter { 0 };
        return ++counter;
    }

    MediaContext media;
    // Every @media condition met while compiling, with what it came to:
    // the set is what it would be for another viewport exactly when each
    // of these comes to the same there (a condition inside a block that
    // was left out was never met, and stays out with its block).
    std::vector<std::pair<std::vector<ComponentValue>, bool>> media_conditions;
    // Whether the last resolution against this set took a length against
    // the viewport. Said by the resolver; the set itself never changes.
    bool has_starting = false; // whether a rule is inside @starting-style
    // Whether a style was made of its element's place among its siblings by
    // something other than a selector (sibling-index(), sibling-count()).
    mutable bool counts_siblings = false;
    mutable unsigned viewport_lengths = 0; // bit 1: against its width; bit 2: its height
    // Container queries (css-conditional-5): the query containers' content
    // boxes as the last layout left them, which the queries and the cq
    // units are answered against; and whether the last resolution asked a
    // container anything, without which the boxes need not be measured.
    ContainerSizes container_sizes;
    mutable bool reads_containers = false;
    // Anchor positioning's (css-anchor-position-1 §9): where the last layout
    // put each anchored box, and where the one before this exchange of
    // styles and layouts had it; whether any style asks at all; and, while
    // the exchange goes on, the styles from before it, and the elements
    // whose transitions wait for it to end.
    std::shared_ptr<AnchorResults const> anchor_results = std::make_shared<AnchorResults const>();
    mutable std::shared_ptr<AnchorResults const> anchor_results_before = anchor_results;
    mutable bool reads_anchors = false;
    enum class Settling : std::uint8_t { No, Rounds, Commit };
    Settling settling = Settling::No;
    mutable std::unordered_map<dom::Element const*, std::shared_ptr<ComputedStyle const>> before_exchange;
    mutable std::unordered_set<dom::Element const*> transitions_waiting;
    AnchorResult const* anchor_result(dom::Element const& element, int box, bool before = false) const
    {
        AnchorResults const& results = before ? *anchor_results_before : *anchor_results;
        auto const found = results.find({ &element, box });
        return found == results.end() ? nullptr : &found->second;
    }
    std::optional<net::Url> document_url; // the base for style attributes' URLs
    StyleAttributeCheck attribute_check; // the page's say on each style attribute; none passes all

    // A sheet's rules, in the cascade layer `layer` names (dotted, as
    // `@import ... layer(a.b)` writes it, with an anonymous layer's segment
    // a name no page can write) when it was imported into one; the layers
    // `layers_first` names are put in order before it, as the importing
    // sheet's `@layer a, b;` statements ahead of its @import do.
    void compile_sheet(std::string_view text, bool user_agent, int& order,
        std::shared_ptr<net::Url const> const& base, std::optional<std::string> const& layer = std::nullopt,
        std::vector<std::string> const& layers_first = {}, dom::Node const* owner = nullptr,
        std::vector<std::vector<ComponentValue>> const& scopes = {}, bool user = false)
    {
        std::shared_ptr<PreparedSheet const> prepared = prepared_sheet(text);
        for (std::string const& name : layers_first)
            layer_path(0, name);
        Context context;
        context.user_agent = user_agent;
        context.user = user;
        context.base = base;
        context.sheet = static_cast<std::uint32_t>(sheet_owners.size());
        sheet_owners.push_back(owner);
        // The scopes an @import put the sheet in (css-cascade-6 §2), as
        // @scope blocks around all of it; one that is no scope leaves the
        // sheet out, its layer named all the same.
        for (std::vector<ComponentValue> const& prelude : scopes) {
            std::optional<ScopeBoundaries> boundaries = parse_scope_boundaries(prelude, nullptr, context.scope != nullptr);
            if (!boundaries) {
                if (layer)
                    layer_path(0, *layer);
                return;
            }
            import_scopes.push_back(std::move(*boundaries));
            auto scope = std::make_shared<ScopeRule>();
            scope->start = import_scopes.back().start ? &*import_scopes.back().start : nullptr;
            scope->end = import_scopes.back().end ? &*import_scopes.back().end : nullptr;
            scope->outer = context.scope;
            scope->sheet = context.sheet;
            context.scope = std::move(scope);
        }
        if (layer)
            context.layer = layer_path(0, *layer);
        compile_rules(*prepared, prepared->sheet->rules, context, order);
        sheets_kept.push_back(std::move(prepared));
    }

    // The prepared sheets the rules point into.
    std::vector<std::shared_ptr<PreparedSheet const>> sheets_kept;
    // The node each sheet came with, in the order they were compiled: a
    // style or link element of the document's, or null. A shadow tree's
    // set is shared by every tree with the same sheets, so its owners are
    // read from the tree instead (Resolver::implicit_scope_root).
    std::vector<dom::Node const*> sheet_owners;
    // The boundaries of the scopes imports put sheets in, which their
    // rules' scope blocks point into.
    std::deque<ScopeBoundaries> import_scopes;

    // css-cascade-5 §6.4.3: the cascade layers, a tree in the order each
    // was first named. Node 0 is the outermost, which holds the rules in no
    // layer; a layer's sublayers come before the rules directly in it.
    struct LayerNode {
        std::vector<int> children; // in the order they were first named
        std::unordered_map<std::string, int> named; // the named ones among them
    };
    std::vector<LayerNode> layers { LayerNode {} };

    int layer_child(int parent, std::string const& name)
    {
        if (auto const found = layers[static_cast<std::size_t>(parent)].named.find(name);
            found != layers[static_cast<std::size_t>(parent)].named.end())
            return found->second;
        int const node = static_cast<int>(layers.size());
        layers.emplace_back();
        layers[static_cast<std::size_t>(parent)].children.push_back(node);
        layers[static_cast<std::size_t>(parent)].named.emplace(name, node);
        return node;
    }

    int anonymous_layer(int parent)
    {
        int const node = static_cast<int>(layers.size());
        layers.emplace_back();
        layers[static_cast<std::size_t>(parent)].children.push_back(node);
        return node;
    }

    // A dotted name, segment by segment, below `parent`.
    int layer_path(int parent, std::string_view dotted)
    {
        int node = parent;
        while (!dotted.empty()) {
            std::size_t const dot = dotted.find('.');
            node = layer_child(node, std::string(dotted.substr(0, dot)));
            if (dot == std::string_view::npos)
                break;
            dotted.remove_prefix(dot + 1);
        }
        return node;
    }

    // `@layer`'s prelude: comma-separated layer names, each identifiers
    // joined by dots with nothing between (`a.b`). nullopt when it is not
    // that; an empty list when it names nothing (an anonymous block).
    static std::optional<std::vector<std::string>> layer_names(std::vector<ComponentValue> const& prelude)
    {
        std::vector<std::string> names;
        std::string current;
        bool want_ident = true; // at a name's start, or after its dot
        bool ended = false; // whitespace after a name: only a comma may come
        for (ComponentValue const& value : prelude) {
            if (value.is_token(Token::Type::Whitespace)) {
                if (!current.empty())
                    ended = true;
                if (!current.empty() && want_ident)
                    return std::nullopt; // `a. b`
                continue;
            }
            if (value.is_token(Token::Type::Comma)) {
                if (current.empty() || want_ident)
                    return std::nullopt;
                names.push_back(std::move(current));
                current.clear();
                want_ident = true;
                ended = false;
                continue;
            }
            if (ended)
                return std::nullopt;
            if (want_ident && value.is_token(Token::Type::Ident)) {
                current += value.token().value;
                want_ident = false;
                continue;
            }
            if (!want_ident && value.is_token(Token::Type::Delim) && value.token().delim == U'.') {
                current += '.';
                want_ident = true;
                continue;
            }
            return std::nullopt;
        }
        if (!current.empty()) {
            if (want_ident)
                return std::nullopt;
            names.push_back(std::move(current));
        } else if (!names.empty()) {
            return std::nullopt; // a trailing comma
        }
        return names;
    }

    // Each rule's layer node becomes the layer's place in the cascade: a
    // walk of the tree that puts every layer's sublayers before it, so the
    // outermost (no layer) comes last of all.
    void finish_layers()
    {
        if (layers.size() == 1) {
            settle_property_rules({});
            settle_counter_styles({});
            settle_position_tries({});
            return; // no layers: every rule is in the outermost, place 0
        }
        std::vector<int> place(layers.size(), 0);
        int next = 0;
        auto const visit = [&](auto const& self, int node) -> void {
            for (int const child : layers[static_cast<std::size_t>(node)].children)
                self(self, child);
            place[static_cast<std::size_t>(node)] = next++;
        };
        visit(visit, 0);
        for (CompiledRule& rule : rules)
            rule.layer = place[static_cast<std::size_t>(rule.layer)];
        for (auto& [name, entries] : keyframes) {
            for (KeyframesEntry& entry : entries)
                entry.layer = place[static_cast<std::size_t>(entry.layer)];
        }
        settle_property_rules(place);
        settle_counter_styles(place);
        settle_position_tries(place);
    }

    // What the rules being compiled sit inside.
    struct Context {
        bool user_agent = false;
        bool user = false;
        std::shared_ptr<net::Url const> base;
        int layer = 0; // the layer node
        std::shared_ptr<ContainerRules const> containers; // the @container blocks the rules are inside
        std::shared_ptr<ScopeRule const> scope; // the @scope block the rules are inside
        std::uint32_t sheet = 0; // which of the set's sheets
        bool starting = false; // inside @starting-style
    };

    void add_rule(SelectorList const* selectors, std::vector<Declaration> const* declarations, Context const& context,
        int& order, std::vector<ComponentValue> const* prelude = nullptr)
    {
        CompiledRule compiled;
        compiled.selectors = selectors;
        compiled.declarations = declarations;
        compiled.prelude = prelude;
        compiled.user_agent = context.user_agent;
        compiled.user = context.user;
        compiled.order = order++;
        compiled.layer = context.layer;
        compiled.base = context.base;
        compiled.containers = context.containers;
        compiled.scope = context.scope;
        compiled.starting = context.starting;
        rules.push_back(std::move(compiled));
    }

    void compile_rules(PreparedSheet const& prepared, std::vector<Rule> const& source, Context const& context, int& order)
    {
        for (Rule const& rule : source) {
            if (rule.is_at_rule()) {
                // @media and @supports blocks whose condition the engine
                // meets contribute their rules in place — the two nest
                // inside each other freely, since this recurses either way;
                // @layer puts its rules in a layer. Other at-rules
                // (@font-face, @keyframes) are read elsewhere or not yet.
                auto const& at = std::get<AtRule>(rule.value);
                if (ascii_ci_equals(at.name, "media")) {
                    bool const matches = media_prelude_matches(at.prelude, media);
                    if (at.has_block)
                        media_conditions.emplace_back(at.prelude, matches);
                    if (at.has_block && matches)
                        compile_rules(prepared, at.child_rules, context, order);
                } else if (ascii_ci_equals(at.name, "container")) {
                    // css-conditional-5 §3: the rules inside apply to an
                    // element when the condition is true for the query
                    // container its ancestors offer, which waits for the
                    // element; one whose prelude does not parse is dropped.
                    if (!at.has_block)
                        continue;
                    std::optional<std::vector<ContainerCondition>> conditions = parse_container_prelude(at.prelude);
                    if (!conditions)
                        continue;
                    Context inner = context;
                    inner.containers = std::make_shared<ContainerRules const>(
                        ContainerRules { std::move(*conditions), context.containers });
                    compile_rules(prepared, at.child_rules, inner, order);
                } else if (ascii_ci_equals(at.name, "scope")) {
                    // css-cascade-6 §3.5: the rules inside apply to the
                    // elements in the block's scopes, which waits for the
                    // element; a block whose prelude is invalid is dropped.
                    auto const read = prepared.scopes.find(&at);
                    if (read == prepared.scopes.end())
                        continue;
                    auto scope = std::make_shared<ScopeRule>();
                    scope->start = read->second.start ? &*read->second.start : nullptr;
                    scope->end = read->second.end ? &*read->second.end : nullptr;
                    scope->outer = context.scope;
                    scope->sheet = context.sheet;
                    Context inner = context;
                    inner.scope = std::move(scope);
                    compile_rules(prepared, at.child_rules, inner, order);
                } else if (ascii_ci_equals(at.name, "starting-style")) {
                    if (!at.has_block)
                        continue;
                    Context inner = context;
                    inner.starting = true;
                    has_starting = true;
                    compile_rules(prepared, at.child_rules, inner, order);
                } else if (ascii_ci_equals(at.name, "supports")) {
                    // Never a --gaps entry, matched or not: an unmet
                    // condition is exactly as unremarkable as an unmet
                    // @media one, not a construct the engine failed to read.
                    if (at.has_block && supports_condition_matches(at.prelude))
                        compile_rules(prepared, at.child_rules, context, order);
                } else if (ascii_ci_equals(at.name, "layer")) {
                    std::optional<std::vector<std::string>> const names = layer_names(at.prelude);
                    if (!names)
                        continue;
                    if (!at.has_block) {
                        // A statement: the layers it names take their places now.
                        for (std::string const& name : *names)
                            layer_path(context.layer, name);
                        continue;
                    }
                    if (names->size() > 1)
                        continue; // a block belongs to one layer
                    Context inner = context;
                    inner.layer = names->empty() ? anonymous_layer(context.layer) : layer_path(context.layer, names->front());
                    compile_rules(prepared, at.child_rules, inner, order);
                } else if (ascii_ci_equals(at.name, "position-try")) {
                    std::vector<ComponentValue const*> const prelude = significant(at.prelude);
                    if (prelude.size() != 1 || !prelude[0]->is_token(Token::Type::Ident) || !prelude[0]->token().value.starts_with("--") || !at.has_block)
                        continue;
                    std::vector<Declaration> kept;
                    for (Rule const& inside : at.child_rules) {
                        if (!inside.is_nested_declarations())
                            continue;
                        for (Declaration const& declaration : inside.nested_declarations().declarations) {
                            if (!declaration.important && position_try_property(lowercase_copy(declaration.name)))
                                kept.push_back(declaration);
                        }
                    }
                    position_tries_read.push_back({ prelude[0]->token().value, std::move(kept), context.layer, order++ });
                } else if (ascii_ci_equals(at.name, "property")) {
                    std::vector<ComponentValue const*> const prelude = significant(at.prelude);
                    if (prelude.size() != 1 || !prelude[0]->is_token(Token::Type::Ident) || !prelude[0]->token().value.starts_with("--")
                        || prelude[0]->token().value.size() < 3 || !at.has_block)
                        continue;
                    std::vector<Declaration> descriptors;
                    for (Rule const& inside : at.child_rules) {
                        if (inside.is_nested_declarations())
                            descriptors.insert(descriptors.end(), inside.nested_declarations().declarations.begin(),
                                inside.nested_declarations().declarations.end());
                    }
                    if (std::optional<Registration> made = property_rule_registration(prelude[0]->token().value, descriptors, initial_value_readers(media)))
                        property_rules_read.push_back(PropertyRuleEntry { std::move(*made), context.layer, order++ });
                } else if (ascii_ci_equals(at.name, "keyframes") || ascii_ci_equals(at.name, "-webkit-keyframes")) {
                    if (std::shared_ptr<KeyframesRule const> made = keyframes_rule(at))
                        keyframes[made->name].push_back({ std::move(made), context.layer, order++ });
                } else if (ascii_ci_equals(at.name, "counter-style")) {
                    if (!at.has_block)
                        continue;
                    std::vector<Declaration> descriptors;
                    for (Rule const& inside : at.child_rules) {
                        if (inside.is_nested_declarations())
                            descriptors.insert(descriptors.end(), inside.nested_declarations().declarations.begin(),
                                inside.nested_declarations().declarations.end());
                    }
                    std::optional<CounterStyleRule> made = counter_style_rule(at.prelude, descriptors,
                        [](ComponentValue const& value) { return parse_number_value(value); });
                    if (made && made->defines_a_style())
                        counter_styles_read.push_back(CounterStyleEntry { std::move(*made), context.layer, order++ });
                } else if (gap_sink() && !ascii_ci_equals(at.name, "font-face") && !ascii_ci_equals(at.name, "import")
                    && !ascii_ci_equals(at.name, "charset")) {
                    // @font-face and @import are read where the sheets and fonts are collected.
                    note_gap("css at-rule", "@" + lowercase_copy(at.name));
                }
                continue;
            }
            if (rule.is_nested_declarations()) {
                // Declarations among a style rule's nested rules: that
                // rule's selectors, at this point in the order.
                auto const parent = prepared.nested_parents.find(&rule.nested_declarations());
                if (parent != prepared.nested_parents.end() && !rule.nested_declarations().declarations.empty())
                    add_rule(parent->second, &rule.nested_declarations().declarations, context, order);
                continue;
            }
            if (!rule.is_qualified())
                continue;
            auto const& qualified = std::get<QualifiedRule>(rule.value);
            auto const read = prepared.selectors.find(&qualified);
            if (read == prepared.selectors.end() || !read->second) {
                if (gap_sink())
                    note_gap("css selector", unparsed_selector_part(qualified.prelude));
                continue; // and every rule nested in it with it
            }
            if (gap_sink()) {
                for (Declaration const& declaration : qualified.declarations)
                    note_refused_value(declaration);
            }
            if (!qualified.declarations.empty() || qualified.child_rules.empty())
                add_rule(&*read->second, &qualified.declarations, context, order, &qualified.prelude);
            // css-nesting-1 §3: the nested rules follow their parent's own
            // declarations, in the order written.
            if (!qualified.child_rules.empty())
                compile_rules(prepared, qualified.child_rules, context, order);
        }
    }
};

std::uint64_t fnv_hash(std::uint64_t key, std::string_view text)
{
    for (char const c : text) {
        key ^= static_cast<unsigned char>(c);
        key *= 1099511628211ull;
    }
    return key;
}

// A shadow tree's sheets in cascade order: its style elements as they come,
// then the sheets its root adopted. A sheet the object model disabled is
// out, and one it changed is what it made. (A stylesheet link inside a
// shadow tree is not read here: nothing is fetched while styles are
// resolved.) `use(mark, text)` is told each: the mark says which sheet and
// which version of it — an object model sheet by its id and version, a
// style element's own text by a hash of it — and `text()` reads it, which
// for a changed object model sheet writes it out.
template<typename Use>
void each_shadow_sheet(dom::ShadowRoot const& root, MediaContext const& media, Use&& use)
{
    std::vector<dom::Node const*> pending(root.children().rbegin(), root.children().rend());
    while (!pending.empty()) {
        dom::Node const* const node = pending.back();
        pending.pop_back();
        if (node->is_element()) {
            auto const& element = static_cast<dom::Element const&>(*node);
            if (element.is_html("style") || element.is_svg("style")) {
                dom::Attr const* const queries = element.find_attribute("media");
                if (queries != nullptr && !media_query_matches(queries->value, media))
                    continue;
                std::string text;
                for (dom::Node const* child : element.children()) {
                    if (child->is_text())
                        text += static_cast<dom::Text const*>(child)->data;
                }
                if (std::shared_ptr<dom::ScriptedSheet> const scripted = element.document().scripted_sheet(element)) {
                    if (scripted->disabled)
                        continue;
                    if (scripted->changed && scripted->source == text) {
                        use(ShadowSheetMark { scripted->id, scripted->version }, [&scripted]() -> std::string const& { return scripted->text(); }, &element);
                        continue;
                    }
                }
                use(ShadowSheetMark { 0, fnv_hash(1469598103934665603ull, text) }, [&text]() -> std::string const& { return text; }, &element);
                continue;
            }
        }
        for (auto child = node->children().rbegin(); child != node->children().rend(); ++child)
            pending.push_back(*child);
    }
    if (std::vector<std::shared_ptr<dom::ScriptedSheet>> const* const adopted = root.document().adopted(root)) {
        for (std::shared_ptr<dom::ScriptedSheet> const& sheet : *adopted) {
            if (!sheet->disabled)
                use(ShadowSheetMark { sheet->id, sheet->version }, [&sheet]() -> std::string const& { return sheet->text(); },
                    static_cast<dom::Element const*>(nullptr));
        }
    }
}

// What a tree's selectors read is what the invalidation of the whole
// document has to know: a class a :host() tests, a sibling one counts.
void RuleSet::take_invalidation_of(RuleSet const& scope)
{
    uses.sibling_combinators = uses.sibling_combinators || scope.uses.sibling_combinators;
    has_starting = has_starting || scope.has_starting;
    uses.positional = uses.positional || scope.uses.positional;
    uses.positional_above = uses.positional_above || scope.uses.positional_above;
    uses.siblings_above = uses.siblings_above || scope.uses.siblings_above;
    uses.places_reach_any = uses.places_reach_any || scope.uses.places_reach_any;
    uses.places_forward_any = uses.places_forward_any || scope.uses.places_forward_any;
    uses.places_forward.insert(scope.uses.places_forward.begin(), scope.uses.places_forward.end());
    uses.places_backward_any = uses.places_backward_any || scope.uses.places_backward_any;
    uses.places_backward.insert(scope.uses.places_backward.begin(), scope.uses.places_backward.end());
    uses.sibling_reach = std::max(uses.sibling_reach, scope.uses.sibling_reach);
    uses.places_reach.insert(scope.uses.places_reach.begin(), scope.uses.places_reach.end());
    uses.nth_of = uses.nth_of || scope.uses.nth_of;
    uses.nth_of_reads_inside = uses.nth_of_reads_inside || scope.uses.nth_of_reads_inside;
    uses.empty = uses.empty || scope.uses.empty;
    uses.empty_above = uses.empty_above || scope.uses.empty_above;
    uses.empty_reach_any = uses.empty_reach_any || scope.uses.empty_reach_any;
    uses.empty_reach.insert(scope.uses.empty_reach.begin(), scope.uses.empty_reach.end());
    uses.has = uses.has || scope.uses.has;
    uses.has_beyond_ancestors = uses.has_beyond_ancestors || scope.uses.has_beyond_ancestors;
    uses.has_siblings = uses.has_siblings || scope.uses.has_siblings;
    has_reads.keys.insert(scope.has_reads.keys.begin(), scope.has_reads.keys.end());
    has_reads.types = has_reads.types || scope.has_reads.types;
    has_reads.unkeyed = has_reads.unkeyed || scope.has_reads.unkeyed;
    has_reads.places = has_reads.places || scope.has_reads.places;
    has_reads.text = has_reads.text || scope.has_reads.text;
    has_reads.other = has_reads.other || scope.has_reads.other;
    uses.has_sibling_reach = std::max(uses.has_sibling_reach, scope.uses.has_sibling_reach);
    uses.has_anchor_siblings = uses.has_anchor_siblings || scope.uses.has_anchor_siblings;
    uses.first_letter = uses.first_letter || scope.uses.first_letter;
    uses.control_values = uses.control_values || scope.uses.control_values;
    uses.directions = uses.directions || scope.uses.directions;
    uses.pointer_states = uses.pointer_states || scope.uses.pointer_states;
    for (auto const& [key, entry] : scope.reach)
        reach[key].take(entry);
    reach_siblings.insert(scope.reach_siblings.begin(), scope.reach_siblings.end());
    // An anchor not kept would be no anchor: a change under it would turn
    // its :has() unseen.
    for (CompoundSelector const* anchor : scope.has_anchors) {
        CompoundSelector const* const kept = keep_has_anchor(*anchor);
        if (kept == nullptr) {
            uses.has_beyond_ancestors = true;
            continue;
        }
        if (scope.has_anchors_above.contains(anchor))
            has_anchors_above.insert(kept);
        Reach& own = has_anchor_reach[kept];
        auto const theirs = scope.has_anchor_reach.find(anchor);
        if (theirs == scope.has_anchor_reach.end()) {
            own.any = true;
            continue;
        }
        own.take(theirs->second);
    }
    media_conditions.insert(media_conditions.end(), scope.media_conditions.begin(), scope.media_conditions.end());
}

RuleSet const* RuleSet::scope_rules(dom::ShadowRoot const& root) const
{
    ShadowScope& scope = shadow_scopes[&root];
    if (scope.checked == pass && pass != 0)
        return scope.rules;
    scope.checked = pass;
    // The same sheets in the same versions as when last read: the same
    // rules, and their texts are neither written out nor read again.
    std::vector<ShadowSheetMark> marks;
    each_shadow_sheet(root, media, [&marks](ShadowSheetMark mark, auto const&, dom::Element const*) { marks.push_back(mark); });
    if (scope.read && marks == scope.marks)
        return scope.rules;
    scope.read = true;
    scope.marks = std::move(marks);
    scope.rules = nullptr;
    std::vector<std::string> sheets;
    each_shadow_sheet(root, media, [&sheets](ShadowSheetMark, auto const& text, dom::Element const*) { sheets.push_back(text()); });
    if (sheets.empty())
        return nullptr;
    std::uint64_t key = 1469598103934665603ull;
    for (std::string const& sheet : sheets) {
        key = fnv_hash(key, sheet);
        key ^= 0xFFu; // between two sheets
        key *= 1099511628211ull;
    }
    std::unique_ptr<RuleSet>& kept = scope_sets[key];
    if (!kept) {
        kept = std::make_unique<RuleSet>();
        kept->media = media;
        kept->document_url = document_url;
        std::shared_ptr<net::Url const> const base = document_url ? std::make_shared<net::Url const>(*document_url) : nullptr;
        int order = 0;
        for (std::string const& sheet : sheets)
            kept->compile_sheet(sheet, false, order, base);
        kept->finish_layers();
        kept->build_index();
        const_cast<RuleSet*>(this)->take_invalidation_of(*kept);
    }
    scope.rules = kept.get();
    return scope.rules;
}

// Whether two computed values are the same, for a restyle deciding whether
// to go on: shared lists by what they hold, custom properties by the object
// (an element that declares any makes a new set each time it is computed,
// and its children are then computed again, which is only ever more work).
template<typename T>
bool same_value(T const& a, T const& b)
{
    return a == b;
}
inline bool same_value(LengthPercent const& a, LengthPercent const& b)
{
    return a.kind == b.kind && a.value == b.value && a.percent == b.percent;
}
inline bool same_value(SvgPaint const& a, SvgPaint const& b)
{
    return a.kind == b.kind && a.color == b.color && a.reference == b.reference && a.has_fallback == b.has_fallback;
}
template<typename T>
bool same_value(std::shared_ptr<T const> const& a, std::shared_ptr<T const> const& b)
{
    return a == b || (a && b && *a == *b);
}
inline bool same_value(std::shared_ptr<CustomProperties const> const& a, std::shared_ptr<CustomProperties const> const& b)
{
    return a == b;
}

// A list of ComputedStyle members, copied or compared together.
template<auto... Fields>
struct StyleFields {
    static void copy(ComputedStyle& to, ComputedStyle const& from) { ((to.*Fields = from.*Fields), ...); }
    static bool same(ComputedStyle const& a, ComputedStyle const& b) { return (same_value(a.*Fields, b.*Fields) && ...); }
};

// One resolution of one document against a RuleSet.
namespace {
bool generated_counts(ComputedStyle const& style);
}

struct Resolver {
    RuleSet const& set;
    StyleMap map;
    // The styles before this resolution, where there were any: a box's
    // before-change style, which its transitions start from
    // (css-transitions-1 §3). The map being brought up to date, for an
    // update; the one being replaced, for a whole resolution.
    StyleMap const* previous_styles = nullptr;
    // The ::first-line styles give_first_line_styles made anew rather than
    // keeping the equal ones the boxes as laid out point at, and one more
    // when an update left any element with another handed-down ::first-letter
    // or ::first-line style than it had (hand_down_first_letters_again).
    std::size_t first_lines_replaced = 0;
    float root_font_size = 16;
    float initial_font_size = 16; // `medium`, in device px
    // The parent's font-weight while an element's declarations are
    // applied: what bolder and lighter are relative to (css-fonts-4 §2.2),
    // however many times the cascade applies them.
    int inherited_weight = 400;
    // bolder or lighter: the weight the table of css-fonts-4 §2.2 gives
    // for the parent's.
    int relative_weight(bool bolder) const
    {
        int const w = inherited_weight;
        if (bolder)
            return w < 350 ? 400 : w < 550 ? 700 : std::max(w, 900);
        return w < 100 ? w : w < 550 ? 100 : w < 750 ? 400 : 700;
    }
    // Rules are matched for five targets at once — the element itself, its
    // ::before, its ::after, its ::first-letter and its ::placeholder — since
    // one selector walk serves all five. Per target and rule: the element (stamp) it last
    // matched and its best matching selector for that element.
    static constexpr int target_count = 11;
    // The marks are kept per rule set: the document's, and one for each
    // kind of shadow tree met (RuleSet::scope_rules).
    struct Scratch {
        std::array<std::vector<int>, target_count> stamp;
        std::array<std::vector<Specificity>, target_count> best;
        std::array<std::vector<int>, target_count> proximity; // of the match `best` is of
    };
    std::unordered_map<RuleSet const*, Scratch> scratch;
    Scratch& scratch_of(RuleSet const& rules)
    {
        Scratch& marks = scratch[&rules];
        if (marks.stamp[0].size() != rules.rules.size()) {
            for (std::size_t target = 0; target < static_cast<std::size_t>(target_count); ++target) {
                marks.stamp[target].assign(rules.rules.size(), 0);
                marks.best[target].assign(rules.rules.size(), Specificity {});
                marks.proximity[target].assign(rules.rules.size(), unscoped);
            }
        }
        return marks;
    }
    int stamp = 0;
    // A rule that matched: which set it is in, and the tree context it
    // matched from (MatchedDeclaration::context).
    struct MatchedRule {
        RuleSet const* rules;
        std::uint32_t rule;
        int context;
    };
    std::array<std::vector<MatchedRule>, target_count> matched_rules; // scratch, reused per element
    AncestorFilter ancestors; // the identifiers of the elements above the one being styled
    int quote_depth = 0; // the nesting of quotation marks so far, in tree order

    // One counter instance: a value, and the depth of the box that made it.
    struct CounterInstance {
        std::string name;
        CounterValue value = 0;
        int depth = 0;
    };
    // The instances in scope, innermost last. CSS 2.1 §12.4.3: the instance
    // a counter-reset makes covers that box, its descendants, and its
    // following siblings with their descendants — so it lives until the walk
    // leaves the box's parent, which is what the mark taken around each
    // children loop does.
    std::vector<CounterInstance> counter_stack;
    int counter_depth = 0; // the depth of the box whose turn it is
    int display_none_depth = 0; // >0 inside a subtree that generates no boxes
    // css-contain-2 §3.3: inside a box under style containment an
    // increment or a set reaches no counter from outside it, and makes one
    // of its own instead. The instances from here up in the stack are the
    // ones made inside the innermost such box.
    std::size_t counter_floor = 0;
    // Whether a box's style containment scopes the counters inside it: it
    // has to be a box of its own for the containment to apply (§3.3, as
    // display: contents is none).
    static bool scopes_counters(ComputedStyle const& style)
    {
        return (style.used_contain() & ComputedStyle::contain_style) != 0 && style.display != Display::Contents;
    }

    // A reset by a later sibling shadows an earlier one's instance of the
    // same name — §12.4.3 says the earlier counter's scope stops there — and
    // so does a second reset of the same name on one box. Both are an
    // instance at this very depth, and there can be at most one, since a
    // deeper one was dropped when its own parent's children were done.
    void reset_counter(std::string const& name, CounterValue value)
    {
        for (std::size_t i = counter_stack.size(); i-- > 0;) {
            if (counter_stack[i].depth < counter_depth)
                break;
            if (counter_stack[i].name == name) {
                counter_stack.erase(counter_stack.begin() + static_cast<std::ptrdiff_t>(i));
                break;
            }
        }
        counter_stack.push_back(CounterInstance { name, value, counter_depth });
    }

    CounterInstance const* innermost_counter(std::string const& name) const
    {
        for (std::size_t i = counter_stack.size(); i-- > 0;) {
            if (counter_stack[i].name == name)
                return &counter_stack[i];
        }
        return nullptr;
    }

    // §12.4.3 again: a counter that no counter-reset put in scope behaves as
    // though one had reset it to zero on the box that asks for it.
    CounterInstance& counter_in_scope(std::string const& name)
    {
        for (std::size_t i = counter_stack.size(); i-- > counter_floor;) {
            if (counter_stack[i].name == name)
                return counter_stack[i];
        }
        counter_stack.push_back(CounterInstance { name, 0, counter_depth });
        return counter_stack.back();
    }

    // A step that would take a counter past what it holds is not taken
    // (css-lists-3 §4.5): the counter stays where it was.
    static CounterValue add_saturating(CounterValue value, CounterValue step)
    {
        CounterValue const sum = value + step; // both within ±2^53: no overflow
        return sum > counter_value_max || sum < counter_value_min ? value : sum;
    }

    // A box's counter work, in the order the properties are applied: reset,
    // then increment, then set. A box that is not generated — display: none,
    // and everything inside it — does none of it.
    void apply_counter_ops(ComputedStyle& style)
    {
        if (display_none_depth > 0)
            return;
        if (style.counter_reset) {
            for (CounterOp const& op : *style.counter_reset)
                reset_counter(op.name, op.value);
        }
        if (style.counter_increment) {
            for (CounterOp const& op : *style.counter_increment) {
                CounterInstance& instance = counter_in_scope(op.name);
                instance.value = add_saturating(instance.value, op.value);
            }
        }
        // css-lists-3 §4.2: a list item adds one to `list-item` of its own
        // accord, unless its counter-increment named that counter itself.
        if (style.display == Display::ListItem && !names_list_item(style.counter_increment.get())) {
            CounterInstance& instance = counter_in_scope("list-item");
            instance.value = add_saturating(instance.value, 1);
        }
        if (style.counter_set) {
            for (CounterOp const& op : *style.counter_set)
                counter_in_scope(op.name).value = op.value;
        }
        // The marker's number, read once the box's own work is done, so an
        // author's reset, increment or set on the item itself all count.
        if (style.display == Display::ListItem) {
            CounterInstance const* const instance = innermost_counter("list-item");
            style.list_item_value = instance ? instance->value : 0;
        }
    }

    static bool names_list_item(CounterOps const* ops)
    {
        if (!ops)
            return false;
        for (CounterOp const& op : *ops) {
            if (op.name == "list-item")
                return true;
        }
        return false;
    }
    // What one `ex` and one `ch` come to for the element being cascaded and
    // for its parent: which face they are of is settled as soon as the font
    // is, and the face is measured by the first length in those units.
    FontRatios own_ratios;
    // The line height `lh` is taken of: the parent's while the element's
    // own font size and line height are settled, then its own.
    LineHeight styled_line;
    float styled_line_font_size = 16;
    LineHeight outer_line;
    float outer_line_font_size = 16;
    LineHeight root_line;
    bool root_vertical = false;
    FontRatios parent_ratios;

    // A length context: this style's font size, with one `ex` and one `ch`
    // of the face it names.
    LengthContext length_context(ComputedStyle const& style, FontRatios const& ratios) const
    {
        return LengthContext { style.font_size, root_font_size, set.media.width, set.media.height, &ratios,
            set.media.device_scale, &set.viewport_lengths, styling ? &container_length_of : nullptr, this, styled_line, styled_line_font_size, root_line, root_vertical };
    }

    // A color-scheme value (css-color-adjust-1 §2): `normal`, or one or more
    // schemes by name with `only` before or after them. Nothing for a value
    // that is neither.
    static std::optional<ComputedStyle::ColorScheme> parse_color_scheme(std::vector<ComponentValue const*> const& values)
    {
        if (values.empty())
            return std::nullopt;
        if (values.size() == 1 && is_ident(values[0], "normal"))
            return ComputedStyle::ColorScheme {};
        ComputedStyle::ColorScheme scheme;
        std::string written;
        std::size_t named = 0;
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (!values[i]->is_token(Token::Type::Ident))
                return std::nullopt;
            std::string_view const word = values[i]->token().value;
            std::string kept(word);
            if (ascii_ci_equals(word, "only")) {
                if (scheme.only || (i != 0 && i + 1 != values.size()))
                    return std::nullopt;
                scheme.only = true;
                continue; // written last, wherever it stood
            } else if (ascii_ci_equals(word, "normal") || ascii_ci_equals(word, "inherit") || ascii_ci_equals(word, "initial")
                || ascii_ci_equals(word, "unset") || ascii_ci_equals(word, "revert") || ascii_ci_equals(word, "revert-layer")
                || ascii_ci_equals(word, "default")) {
                return std::nullopt;
            } else {
                ++named;
                if (ascii_ci_equals(word, "light")) {
                    scheme.light = true;
                    kept = "light";
                } else if (ascii_ci_equals(word, "dark")) {
                    scheme.dark = true;
                    kept = "dark";
                }
            }
            written += (written.empty() ? "" : " ") + kept;
        }
        if (named == 0)
            return std::nullopt; // `only` by itself names no scheme
        if (scheme.only)
            written += " only";
        scheme.written = std::make_shared<std::string const>(std::move(written));
        return scheme;
    }

    // The schemes the page says it is fine in, by its <meta
    // name=color-scheme> (HTML §4.2.5.3): what `color-scheme: normal` stands
    // for. `normal` for a page with no such element. Found once for each
    // document this resolution meets.
    ComputedStyle::ColorScheme const& page_color_scheme(dom::Element const& element)
    {
        dom::Document const* const document = &element.document();
        if (document == page_scheme_document)
            return page_scheme;
        page_scheme_document = document;
        page_scheme = ComputedStyle::ColorScheme {};
        // The first such element, in tree order, whose content is a value
        // of the property.
        std::size_t looked_at = 0;
        std::function<bool(dom::Node const&)> const find = [&](dom::Node const& node) {
            for (dom::Node const* child : node.children()) {
                if (!child->is_element() || ++looked_at > 4096)
                    continue;
                dom::Element const& one = static_cast<dom::Element const&>(*child);
                if (one.is_html("meta")) {
                    dom::Attr const* const name = one.find_attribute("name");
                    dom::Attr const* const content = one.find_attribute("content");
                    if (name && content && ascii_ci_equals(name->value, "color-scheme")) {
                        std::vector<ComponentValue> const parsed = parse_component_value_list(content->value);
                        if (std::optional<ComputedStyle::ColorScheme> const scheme = parse_color_scheme(significant(parsed))) {
                            page_scheme = *scheme;
                            return true;
                        }
                    }
                }
                // (A page's own are in its head; a body's are looked for too,
                // without going down into every paragraph for them.)
                if ((one.is_html("html") || one.is_html("head") || one.is_html("body")) && find(one))
                    return true;
            }
            return false;
        };
        find(*document);
        return page_scheme;
    }
    dom::Document const* page_scheme_document = nullptr;
    ComputedStyle::ColorScheme page_scheme;

    // The scheme used for an element (css-color-adjust-1 §2.1): the one the
    // reader prefers where the element is fine in both, else the one it
    // names — dark for an element that names dark and not light — and for
    // `normal` what the page's own schemes give, light where it names none.
    bool uses_dark_scheme(ComputedStyle::ColorScheme const& scheme, dom::Element const& element)
    {
        ComputedStyle::ColorScheme const& asked = scheme.normal() ? page_color_scheme(element) : scheme;
        if (asked.light && asked.dark)
            return set.media.preferences.dark;
        return asked.dark;
    }

    // What the root element inherits: the initial values, with the size
    // and the kind of face the reader has unstyled text begin at.
    void begin_with_preferences(ComputedStyle& initial) const
    {
        initial.font_size = initial_font_size;
        if (set.media.preferences.sans_serif_default) {
            static std::shared_ptr<std::vector<std::string> const> const sans
                = std::make_shared<std::vector<std::string> const>(std::vector<std::string> { "sans-serif" });
            initial.font_family = sans;
        }
    }

    explicit Resolver(RuleSet const& the_set)
        : set(the_set)
    {
        // `medium`, the initial font size: 16 CSS px unless the reader has
        // text begin at another size, in device px.
        initial_font_size = set.media.preferences.medium_font_size * set.media.device_scale;
        root_font_size = initial_font_size;
        // A resolution reads each shadow tree's sheets afresh, once.
        ++set.pass;
    }

    // The element whose declarations are being applied, and whether for one
    // of its pseudo-elements: whom the cq units measure from.
    dom::Element const* styling = nullptr;
    bool styling_pseudo = false;

    // --- Styles shared between elements (SharedStyles) ---------------------
    // Counts the reads of where the element being styled stands in the
    // tree; one that moved during a cascade keeps its style from being shared.
    mutable std::size_t element_reads = 0;
    // Whether the cascade last run met a keyword that rolls it back.
    bool cascade_rolled_back = false;
    // Whether this resolution has looked at what the set's kept styles were made under.
    bool shared_checked = false;
    // Where the elements given a ::first-letter or ::first-line style by
    // their own cascade are noted (StyleRecord::first_style_owners); null
    // for a resolution that keeps no record.
    std::unordered_set<dom::Element const*>* first_style_owners = nullptr;

    // Whether two styles hand their children the same values: the inherited
    // properties, and the two things a child takes that follow from
    // properties which do not inherit.
    static bool hand_down_the_same(ComputedStyle const& a, ComputedStyle const& b)
    {
        if (!InheritedFields::same(a, b))
            return false;
        // justify-items: legacy is handed to the children (css-align-3 §6.3).
        if ((a.justify_items_word.legacy || b.justify_items_word.legacy) && !(a.justify_items_word == b.justify_items_word))
            return false;
        // The decorations a box hands its children follow from fields that
        // do not inherit (its own text-decoration): compared as lists.
        auto const handed_a = propagated_decorations(a);
        auto const handed_b = propagated_decorations(b);
        if (handed_a == handed_b)
            return true;
        if (!handed_a || !handed_b)
            return false;
        return *handed_a == *handed_b;
    }

    // Counter style names are found from the tree of the sheet that wrote
    // them outward (css-counter-styles-3 §3, css-scoping-1 §3.5): which
    // tree that is follows from the element and from where the declaration
    // being applied reached it from (MatchedDeclaration::context).
    CounterStyleFinder counter_style_finder;
    std::unordered_map<dom::Node const*, CounterStyleScope> counter_style_scopes; // by tree; null the document's
    int declaration_context = 0;
    dom::Node const* declaration_tree() const
    {
        if (styling == nullptr || !styling->document().has_shadow_trees())
            return nullptr;
        ++element_reads;
        dom::Element const& element = *styling;
        auto const tree_of = [](dom::Node const& node) -> dom::Node const* {
            dom::Node const& root = node.root();
            return root.is_shadow_root() ? &root : nullptr;
        };
        if (declaration_context == 0)
            return tree_of(element);
        if (declaration_context > 0) {
            // ::part(): the tree the host is in.
            dom::Node const* const own = tree_of(element);
            return own ? tree_of(static_cast<dom::ShadowRoot const*>(own)->host()) : nullptr;
        }
        if (declaration_context == -1000)
            return element.shadow_root(); // :host
        // ::slotted(): the slot's tree, the first slot's at -1.
        dom::Element const* slot = element.assigned_slot();
        for (int at = -1; slot != nullptr && at > declaration_context; --at)
            slot = slot->assigned_slot();
        return slot ? tree_of(*slot) : nullptr;
    }
    CounterStyleScope const* counter_scope_of(dom::Node const* tree)
    {
        if (auto const found = counter_style_scopes.find(tree); found != counter_style_scopes.end())
            return &found->second;
        CounterStyleScope scope;
        if (tree == nullptr) {
            scope.rules = &set.counter_styles;
        } else {
            dom::ShadowRoot const& root = static_cast<dom::ShadowRoot const&>(*tree);
            if (RuleSet const* const own = set.scope_rules(root))
                scope.rules = &own->counter_styles;
            dom::Node const& outside = root.host().root();
            scope.outer = counter_scope_of(outside.is_shadow_root() ? &outside : nullptr);
        }
        return &counter_style_scopes.emplace(tree, scope).first->second;
    }
    // list-style-type's value and the style counter() names (css-lists-3
    // §3.4, css-counter-styles-3 §4): a counter style's name, found here or
    // not, symbols(), none, and for the property a string.
    std::optional<ListStyleType> read_counter_style(ComponentValue const* value, bool for_marker)
    {
        if (!value)
            return std::nullopt;
        if (value->is_token(Token::Type::Ident)) {
            std::string const& written = value->token().value;
            if (ascii_ci_equals(written, "none"))
                return ListStyleType::none();
            if (!counter_style_name_is_valid(written, false))
                return std::nullopt;
            std::string name = counter_style_name(written);
            std::shared_ptr<CounterStyle const> found = counter_style_finder.find(counter_scope_of(declaration_tree()), name);
            return ListStyleType::named(std::move(name), std::move(found));
        }
        if (value->is_function() && ascii_ci_equals(value->function().name, "symbols")) {
            if (std::optional<SymbolsFunction> made = symbols_function(value->function().values))
                return ListStyleType::symbols(std::move(*made));
            return std::nullopt;
        }
        if (for_marker && value->is_token(Token::Type::String))
            return ListStyleType::string(value->token().value);
        return std::nullopt;
    }
    static CounterFlow counter_flow(ComputedStyle const& style)
    {
        CounterFlow flow;
        flow.rtl = style.direction == Direction::Rtl;
        if (style.writing_mode == WritingMode::VerticalRl || style.writing_mode == WritingMode::SidewaysRl)
            flow.lines = CounterFlow::Lines::VerticalRl;
        else if (style.writing_mode == WritingMode::VerticalLr || style.writing_mode == WritingMode::SidewaysLr)
            flow.lines = CounterFlow::Lines::VerticalLr;
        return flow;
    }

    // The place of the element being styled among its siblings, from 1, or
    // how many they are, it too: a pseudo-element's is its element's.
    int sibling_place(bool count) const
    {
        if (!styling)
            return 1;
        ++element_reads;
        set.counts_siblings = true;
        dom::Node const* const parent = styling->parent();
        if (!parent)
            return 1;
        int elements = 0;
        for (dom::Node const* const node : parent->children()) {
            elements += node->is_element() ? 1 : 0;
            if (!count && node == styling)
                break;
        }
        return elements;
    }

    // One cq unit for the element being styled (css-conditional-5 §5.1):
    // 1% of the nearest query container that answers size queries on the
    // unit's axis — a size container on either, an inline-size container
    // on its inline axis — and of the viewport's size there when none
    // does (the small viewport: the same as the others here).
    static float container_length_of(void const* source, char unit)
    {
        Resolver const& self = *static_cast<Resolver const*>(source);
        self.set.reads_containers = true;
        ++self.element_reads;
        // The size along one physical axis: true for the width.
        auto const along = [&](bool width_axis) -> float {
            dom::Node const* node = self.styling_pseudo ? self.styling : dom::flat_parent(*self.styling);
            for (; node; node = dom::flat_parent(*node)) {
                if (!node->is_element())
                    continue;
                auto const& candidate = static_cast<dom::Element const&>(*node);
                auto const found = self.map.find(&candidate);
                if (found == self.map.end())
                    continue;
                ComputedStyle const& style = found->second;
                bool const both = (style.container_type & ComputedStyle::container_size) != 0;
                bool const inline_axis = (style.container_type & ComputedStyle::container_inline_size) != 0;
                bool const inline_is_width = !is_vertical(style.writing_mode);
                if (!both && !(inline_axis && inline_is_width == width_axis))
                    continue;
                auto const measured = self.set.container_sizes.find(&candidate);
                if (measured == self.set.container_sizes.end())
                    break; // a container not laid out yet: the viewport's, until it is
                return width_axis ? measured->second.width : measured->second.height;
            }
            return width_axis ? self.set.media.width : self.set.media.height;
        };
        // The logical units read the element's writing mode, which its
        // parent's stands for while its own is being computed.
        bool vertical = false;
        dom::Node const* const holder = self.styling_pseudo ? self.styling : dom::flat_parent(*self.styling);
        if (holder && holder->is_element()) {
            if (auto const found = self.map.find(static_cast<dom::Element const*>(holder)); found != self.map.end())
                vertical = is_vertical(found->second.writing_mode);
        }
        switch (unit) {
        case 'w': return along(true);
        case 'h': return along(false);
        case 'i': return along(!vertical);
        case 'b': return along(vertical);
        case 'n': return std::min(along(true), along(false));
        default: return std::max(along(true), along(false));
        }
    }

    // Two values the same, whitespace aside: what a style feature compares
    // a custom property's computed value with (css-conditional-5 §2.3).
    static bool same_values(std::span<ComponentValue const> a, std::span<ComponentValue const> b)
    {
        auto const skip = [](std::span<ComponentValue const> values, std::size_t i) {
            while (i < values.size() && values[i].is_token(Token::Type::Whitespace))
                ++i;
            return i;
        };
        std::size_t i = skip(a, 0);
        std::size_t j = skip(b, 0);
        while (i < a.size() && j < b.size()) {
            ComponentValue const& x = a[i];
            ComponentValue const& y = b[j];
            if (x.is_token() != y.is_token() || x.is_function() != y.is_function())
                return false;
            if (x.is_token()) {
                Token const& p = x.token();
                Token const& q = y.token();
                if (p.type != q.type || p.value != q.value || p.delim != q.delim || p.unit != q.unit
                    || p.numeric_value != q.numeric_value)
                    return false;
            } else if (x.is_function()) {
                if (!ascii_ci_equals(x.function().name, y.function().name)
                    || !same_values(x.function().values, y.function().values))
                    return false;
            } else if (x.block().open != y.block().open || !same_values(x.block().values, y.block().values)) {
                return false;
            }
            i = skip(a, i + 1);
            j = skip(b, j + 1);
        }
        return i == a.size() && j == b.size();
    }

    // The query container a condition asks (css-conditional-5 §2.1): the
    // nearest flat-tree ancestor — the originating element itself for a
    // pseudo-element — that has the condition's name, when it gives one,
    // and whose container type answers what the query asks.
    std::pair<dom::Element const*, ComputedStyle const*> query_container(ContainerCondition const& condition,
        dom::Element const& element, bool pseudo) const
    {
        dom::Node const* node = pseudo ? &element : dom::flat_parent(element);
        for (; node; node = dom::flat_parent(*node)) {
            if (!node->is_element())
                continue;
            auto const& candidate = static_cast<dom::Element const&>(*node);
            auto const found = map.find(&candidate);
            if (found == map.end())
                continue;
            ComputedStyle const& style = found->second;
            if (!condition.name.empty()
                && std::find(style.container_names.begin(), style.container_names.end(), condition.name)
                    == style.container_names.end())
                continue;
            if (condition.needs_size
                && (style.container_type & (ComputedStyle::container_size | ComputedStyle::container_inline_size)) == 0)
                continue;
            if (condition.needs_size && (style.container_type & ComputedStyle::container_size) == 0
                && !condition.inline_axis_answers(is_vertical(style.writing_mode)))
                continue;
            if (condition.needs_scroll_state && (style.container_type & ComputedStyle::container_scroll_state) == 0)
                continue;
            if (condition.needs_anchored && (style.container_type & ComputedStyle::container_anchored) == 0)
                continue;
            return { &candidate, &style };
        }
        return { nullptr, nullptr };
    }

    QueryTruth answer(ContainerCondition const& condition, dom::Element const& element, bool pseudo) const
    {
        auto const [container, style] = query_container(condition, element, pseudo);
        if (!container)
            return QueryTruth::Unknown;
        if (!condition.query)
            return QueryTruth::True;
        ContainerProbe probe;
        if ((style->container_type & (ComputedStyle::container_size | ComputedStyle::container_inline_size)) != 0) {
            if (auto const measured = set.container_sizes.find(container); measured != set.container_sizes.end())
                probe.size = measured->second;
            probe.inline_only = (style->container_type & ComputedStyle::container_size) == 0;
            probe.vertical = is_vertical(style->writing_mode);
        }
        FontRatios const ratios(*style);
        LengthContext const context = length_context(*style, ratios);
        probe.length = [&](std::vector<ComponentValue> const& values) -> std::optional<double> {
            ComponentValue const* only = nullptr;
            for (ComponentValue const& value : values) {
                if (value.is_token(Token::Type::Whitespace))
                    continue;
                if (only)
                    return std::nullopt;
                only = &value;
            }
            if (!only)
                return std::nullopt;
            std::optional<LengthPercent> const length = parse_length_percent(*only, context, false, false);
            if (!length || (length->kind != LengthPercent::Kind::Px && !(length->kind == LengthPercent::Kind::Calc && length->percent == 0)))
                return std::nullopt;
            return static_cast<double>(length->value);
        };
        probe.style = [&](std::string const& property, std::vector<ComponentValue> const* value) -> QueryTruth {
            // Custom properties, as the shipping engines answer: a
            // standard property's is not asked of the style here.
            if (!property.starts_with("--"))
                return QueryTruth::Unknown;
            std::vector<ComponentValue> const* const have = style->custom ? style->custom->find(property) : nullptr;
            if (!value)
                return have ? QueryTruth::True : QueryTruth::False;
            if (!have)
                return QueryTruth::False;
            return same_values(*have, *value) ? QueryTruth::True : QueryTruth::False;
        };
        probe.anchored = [&](FallbackQuery const* query) -> QueryTruth {
            AnchorStyle const& anchoring = anchor_style_of(*style);
            AnchorStyle::Fallback const* const applied = anchoring.applied >= 0 && static_cast<std::size_t>(anchoring.applied) < anchoring.fallbacks.size()
                ? &anchoring.fallbacks[static_cast<std::size_t>(anchoring.applied)]
                : nullptr;
            AnchorResult const* const at = set.anchor_result(*container, 0);
            bool const holds = !query ? applied != nullptr
                                      : fallback_answers(*query, applied, at ? at->cb_mode : WritingMode::HorizontalTb, at && at->cb_rtl,
                                            style->writing_mode, style->direction == Direction::Rtl);
            return holds ? QueryTruth::True : QueryTruth::False;
        };
        return evaluate(*condition.query, probe);
    }

    // Whether every @container block around a rule holds for the element:
    // in each, one condition true.
    bool containers_hold(ContainerRules const& rules, dom::Element const& element, bool pseudo) const
    {
        set.reads_containers = true;
        for (ContainerRules const* block = &rules; block; block = block->outer.get()) {
            bool any = false;
            for (ContainerCondition const& condition : block->conditions) {
                if (answer(condition, element, pseudo) == QueryTruth::True) {
                    any = true;
                    break;
                }
            }
            if (!any)
                return false;
        }
        return true;
    }

    static std::size_t target_of(ComplexSelector const& selector)
    {
        switch (selector.pseudo_element) {
        case ComplexSelector::PseudoElement::None:
        case ComplexSelector::PseudoElement::Slotted:
        case ComplexSelector::PseudoElement::Part:
            return 0;
        case ComplexSelector::PseudoElement::Before:
            return 1;
        case ComplexSelector::PseudoElement::After:
            return 2;
        case ComplexSelector::PseudoElement::FirstLetter:
            return 3;
        case ComplexSelector::PseudoElement::Placeholder:
            return 4;
        case ComplexSelector::PseudoElement::FirstLine:
            return 5;
        case ComplexSelector::PseudoElement::Marker:
            return 6;
        case ComplexSelector::PseudoElement::ControlPart:
            return is_control_track(selector.control_part) ? 7 : 8;
        case ComplexSelector::PseudoElement::Backdrop:
            return 9;
        case ComplexSelector::PseudoElement::Selection:
            return 10;
        }
        return 0;
    }

    // --- @scope (css-cascade-6 §3.5) ----------------------------------------------

    // One scope of an @scope block that an element is in: its root — null
    // for the whole tree — and the steps from the element up to it.
    struct ScopeActivation {
        dom::Element const* root;
        int proximity;
    };
    struct ScopeAsked {
        ScopeRule const* scope;
        dom::Element const* element;
        dom::Node const* tree;
        bool operator==(ScopeAsked const&) const = default;
    };
    struct ScopeAskedHash {
        std::size_t operator()(ScopeAsked const& asked) const
        {
            std::size_t hash = std::hash<void const*>()(asked.scope);
            hash = hash * 1099511628211ull ^ std::hash<void const*>()(asked.element);
            return hash * 1099511628211ull ^ std::hash<void const*>()(asked.tree);
        }
    };
    // The scopes each element met is in, nearest first: an element's are
    // found from its parent's, so a walk down the tree asks each once.
    std::unordered_map<ScopeAsked, std::vector<ScopeActivation>, ScopeAskedHash> scope_activations;
    // The elements a shadow tree's sheets came with, in the order the
    // tree's set compiled them.
    std::unordered_map<dom::Node const*, std::vector<dom::Element const*>> shadow_sheet_owners;

    // The element above, for a scope: the parent, or from the top of a
    // shadow tree its host. The rules of a shadow tree go no higher than
    // that host.
    static dom::Element const* scope_parent(dom::Element const& element, dom::Node const* tree)
    {
        if (tree != nullptr && &static_cast<dom::ShadowRoot const&>(*tree).host() == &element)
            return nullptr;
        dom::Node const* const above = element.parent();
        if (above == nullptr)
            return nullptr;
        if (above->is_element())
            return static_cast<dom::Element const*>(above);
        if (above->is_shadow_root())
            return &static_cast<dom::ShadowRoot const&>(*above).host();
        return nullptr;
    }

    // §3.5.4: the root of a block that names no start — the parent element
    // of the node that owns the sheet; with none, in a shadow tree its
    // host; else the whole tree, which is null here.
    dom::Element const* implicit_scope_root(ScopeRule const& scope, RuleSet const& rules, dom::Node const* tree)
    {
        dom::Node const* owner = nullptr;
        if (tree == nullptr) {
            if (scope.sheet < rules.sheet_owners.size())
                owner = rules.sheet_owners[scope.sheet];
        } else {
            auto const [found, added] = shadow_sheet_owners.try_emplace(tree);
            if (added) {
                each_shadow_sheet(static_cast<dom::ShadowRoot const&>(*tree), set.media,
                    [&](ShadowSheetMark, auto const&, dom::Element const* element) { found->second.push_back(element); });
            }
            if (scope.sheet < found->second.size())
                owner = found->second[scope.sheet];
        }
        if (owner != nullptr) {
            if (dom::Node const* const above = owner->parent()) {
                if (above->is_element())
                    return static_cast<dom::Element const*>(above);
                if (above->is_shadow_root())
                    return &static_cast<dom::ShadowRoot const&>(*above).host();
            }
        }
        if (tree != nullptr)
            return &static_cast<dom::ShadowRoot const&>(*tree).host();
        return nullptr;
    }

    // The scopes of an @scope block the element is in, nearest first. It is
    // in one that starts at itself when it matches the block's start (with
    // :scope a root of the block around, in one of whose scopes it has to
    // be); and in each its parent is in, unless it matches the block's end
    // with :scope that scope's root.
    std::vector<ScopeActivation> const& scope_activations_of(ScopeRule const& scope, dom::Element const& element,
        RuleSet const& rules, dom::Node const* tree)
    {
        ScopeAsked const asked { &scope, &element, tree };
        if (auto const found = scope_activations.find(asked); found != scope_activations.end())
            return found->second;
        static std::vector<ScopeActivation> const everywhere { ScopeActivation { nullptr, unscoped } };
        std::vector<ScopeActivation> const& around = scope.outer ? scope_activations_of(*scope.outer, element, rules, tree) : everywhere;
        std::vector<ScopeActivation> made;
        if (!around.empty()) {
            dom::Element const* const outer_root = scope_root();
            dom::Element const* const implicit = scope.start ? nullptr : implicit_scope_root(scope, rules, tree);
            auto const stopped = [&](dom::Element const* root) {
                if (!scope.end)
                    return false;
                set_scope_root(root);
                return matches(*scope.end, element);
            };
            // A root that matches its own end starts a scope with nothing
            // in it (`to (:scope)`).
            bool starts = false;
            if (scope.start) {
                for (ScopeActivation const& outer : around) {
                    set_scope_root(outer.root);
                    if (matches(*scope.start, element)) {
                        starts = true;
                        break;
                    }
                }
            } else {
                starts = implicit == &element;
            }
            if (starts && !stopped(&element))
                made.push_back(ScopeActivation { &element, 0 });
            if (dom::Element const* const above = scope_parent(element, tree)) {
                for (ScopeActivation const& from : scope_activations_of(scope, *above, rules, tree)) {
                    if (!stopped(from.root))
                        made.push_back(ScopeActivation { from.root, from.proximity + 1 });
                }
            } else if (!scope.start && implicit == nullptr && !stopped(nullptr)) {
                // The whole tree: its root is the tree's own, one step up.
                made.push_back(ScopeActivation { nullptr, 1 });
            }
            set_scope_root(outer_root);
        }
        return scope_activations.emplace(asked, std::move(made)).first->second;
    }

    // The rules matching the element, per target, each with the
    // specificity of its best matching selector and the tree it is from:
    // the built-in sheet's, those of the element's own tree — the
    // document's, or its shadow tree's — and those that reach it across a
    // shadow boundary: the :host rules of the tree it hosts, the
    // ::slotted() rules of the trees whose slots take it, and the ::part()
    // rules of the tree its host is in.
    void matching_rules(dom::Element const& element)
    {
        ++stamp;
        for (std::vector<MatchedRule>& out : matched_rules)
            out.clear();
        dom::ShadowRoot const* tree = nullptr;
        if (element.document().has_shadow_trees()) {
            if (dom::Node const& root = element.root(); root.is_shadow_root())
                tree = &static_cast<dom::ShadowRoot const&>(root);
        }
        auto const consider = [&](RuleSet const& rules, std::vector<RuleSet::Candidate> const& candidates, int context,
                                  auto const& accepts) {
            if (candidates.empty())
                return;
            Scratch& marks = scratch_of(rules);
            for (RuleSet::Candidate const& candidate : candidates) {
                if (!ancestors.may_contain_all(candidate.ancestor_hashes))
                    continue;
                CompiledRule const& rule = rules.rules[candidate.rule];
                ComplexSelector const& selector = rule.selectors->selectors[candidate.selector];
                int proximity = unscoped;
                if (rule.scope) {
                    // A scoped rule: the nearest of its block's scopes the
                    // element is in where the selector matches, :scope
                    // being that scope's root.
                    bool matched = false;
                    dom::Element const* const outer_root = scope_root();
                    for (ScopeActivation const& activation : scope_activations_of(*rule.scope, element, rules, shadow_scope())) {
                        set_scope_root(activation.root);
                        if (accepts(rule, selector)) {
                            proximity = activation.proximity;
                            matched = true;
                            break;
                        }
                    }
                    set_scope_root(outer_root);
                    if (!matched)
                        continue;
                } else if (!accepts(rule, selector)) {
                    continue;
                }
                std::size_t const target = target_of(selector);
                if ((target == 7 || target == 8) && !has_control_part(element, selector.control_part))
                    continue;
                if (target == 9 && !element.in_top_layer())
                    continue;
                if (rule.containers && !containers_hold(*rule.containers, element, target != 0))
                    continue;
                if (marks.stamp[target][candidate.rule] != stamp) {
                    marks.stamp[target][candidate.rule] = stamp;
                    marks.best[target][candidate.rule] = selector.specificity;
                    marks.proximity[target][candidate.rule] = proximity;
                    matched_rules[target].push_back(MatchedRule { &rules, candidate.rule, context });
                } else if (selector.specificity > marks.best[target][candidate.rule]
                    || (selector.specificity == marks.best[target][candidate.rule] && proximity < marks.proximity[target][candidate.rule])) {
                    marks.best[target][candidate.rule] = selector.specificity;
                    marks.proximity[target][candidate.rule] = proximity;
                }
            }
        };
        // The rules of one set filed under what the element is.
        auto const indexed = [&](RuleSet const& rules, auto const& accepts) {
            auto const bucket = [&](std::unordered_map<std::uint32_t, std::vector<RuleSet::Candidate>> const& filed, std::uint32_t key) {
                if (auto const it = filed.find(key); it != filed.end())
                    consider(rules, it->second, 0, accepts);
            };
            if (!rules.by_id.empty()) {
                if (dom::Element::SelectorNames const& names = element.selector_names(); names.has_id)
                    bucket(rules.by_id, names.id.hash);
            }
            if (!rules.by_class.empty())
                for_each_class_hash(element, [&](std::uint32_t hash) { bucket(rules.by_class, hash); });
            bucket(rules.by_type, element.type_hash());
            if (!rules.by_attribute.empty()) {
                for (std::uint32_t const hash : element.selector_names().attribute_hashes)
                    bucket(rules.by_attribute, hash);
            }
            if (!rules.root_rules.empty() && element.parent() != nullptr && element.parent()->type() == dom::NodeType::Document)
                consider(rules, rules.root_rules, 0, accepts);
            consider(rules, rules.universal, 0, accepts);
        };
        dom::Node const* const outer_scope = shadow_scope();
        auto const as_itself = [&](CompiledRule const&, ComplexSelector const& selector) { return matches(selector, element); };
        // The built-in sheet and the user's style every element; the document's own
        // sheets only the elements of the document's tree.
        set_shadow_scope(nullptr);
        indexed(set, [&](CompiledRule const& rule, ComplexSelector const& selector) {
            return (tree == nullptr || rule.user_agent || rule.user) && matches(selector, element);
        });
        if (tree != nullptr) {
            if (RuleSet const* const own = set.scope_rules(*tree)) {
                set_shadow_scope(tree);
                indexed(*own, as_itself);
            }
            // ::part(): the rules of the tree the host is in, for an
            // element that names itself a part.
            if (element.find_attribute("part") != nullptr) {
                dom::Element const& host = tree->host();
                dom::Node const& host_root = host.root();
                dom::ShadowRoot const* const host_tree
                    = host_root.is_shadow_root() ? &static_cast<dom::ShadowRoot const&>(host_root) : nullptr;
                if (RuleSet const* const outer = host_tree != nullptr ? set.scope_rules(*host_tree) : &set) {
                    set_shadow_scope(host_tree);
                    consider(*outer, outer->part_rules, 1, [&](CompiledRule const&, ComplexSelector const& selector) {
                        return matches_part(selector, element) && matches(selector, host);
                    });
                }
            }
        }
        if (dom::ShadowRoot const* const hosted = element.shadow_root()) {
            if (RuleSet const* const inner = set.scope_rules(*hosted)) {
                set_shadow_scope(hosted);
                consider(*inner, inner->host_rules, -1000, as_itself);
            }
        }
        // ::slotted(): the slot that takes the element, and the slot that
        // takes that slot, each in a tree further in. A slot is never one
        // of what a slot holds once nested slots are flattened — what it
        // holds stands in its place — so it takes none of these.
        int context = -1;
        dom::Element const* const first_slot = element.is_html("slot") ? nullptr : element.assigned_slot();
        for (dom::Element const* slot = first_slot; slot != nullptr; slot = slot->assigned_slot(), --context) {
            dom::Node const& slot_root = slot->root();
            if (!slot_root.is_shadow_root())
                break;
            RuleSet const* const rules = set.scope_rules(static_cast<dom::ShadowRoot const&>(slot_root));
            if (rules == nullptr)
                continue;
            set_shadow_scope(&slot_root);
            consider(*rules, rules->slotted_rules, context, [&](CompiledRule const&, ComplexSelector const& selector) {
                return matches_slotted(selector, element) && matches(selector, *slot);
            });
        }
        set_shadow_scope(outer_scope);
        for (std::vector<MatchedRule>& out : matched_rules) {
            std::sort(out.begin(), out.end(), [](MatchedRule const& a, MatchedRule const& b) {
                return a.context != b.context ? a.context < b.context : a.rule < b.rule;
            });
        }
    }

    // The dom::folded_name_hash of each of the element's classes as its
    // style sees them ('.' and the name): what a SMIL animation makes of the
    // attribute while one animates it, else the names kept with the element.
    template <typename Use>
    static void for_each_class_hash(dom::Element const& element, Use const& use)
    {
        if (dom::DocumentSmilBase const* const smil = element.document().smil.get()) {
            if (std::string const* const animated = smil->animated_class(element)) {
                for_each_class(*animated, [&](std::string_view name) { use(dom::folded_name_hash('.', name)); });
                return;
            }
        }
        for (dom::Element::SelectorName const& name : element.selector_names().classes)
            use(name.hash);
    }

    // The identifiers an element offers to the selectors of its descendants.
    static std::vector<std::uint32_t> identifier_hashes(dom::Element const& element)
    {
        std::vector<std::uint32_t> hashes;
        dom::Element::SelectorNames const& names = element.selector_names();
        hashes.reserve(2 + names.classes.size());
        hashes.push_back(element.type_hash());
        if (names.has_id)
            hashes.push_back(names.id.hash);
        for_each_class_hash(element, [&](std::uint32_t hash) { hashes.push_back(hash); });
        return hashes;
    }

    // Elements whose content is not a document subtree get no generated
    // boxes: replaced elements, form controls and line breaks.
    static bool can_generate(dom::Element const& element)
    {
        if (!element.is_html())
            return true;
        for (std::string_view const name :
            { "img", "br", "input", "textarea", "select", "iframe", "video", "audio", "canvas", "hr" }) {
            if (element.is_html(name))
                return false;
        }
        return true;
    }

    static bool generates_box(ComputedStyle const& pseudo)
    {
        return pseudo.content.kind == Content::Kind::Items && pseudo.display != Display::None
            && pseudo.display != Display::TableColumn && pseudo.display != Display::TableColumnGroup;
    }

    // The text a generated box shows: its content items resolved in tree
    // order — attributes read off the element, quotation marks chosen by
    // the nesting depth (the pair at the depth, the last pair for anything
    // deeper; open-quote then goes one deeper, close-quote first comes one
    // back; quotes: none inserts nothing).
    std::string content_text(dom::Element const& element, ComputedStyle const& pseudo)
    {
        return items_text(element, pseudo, pseudo.content.items);
    }

    // The alternative text of a generated box, resolved at the same point
    // of the walk; its quotation marks, had it any, move no depth.
    std::optional<std::string> alt_text(dom::Element const& element, ComputedStyle const& pseudo)
    {
        if (!pseudo.content.alt)
            return std::nullopt;
        int const depth = quote_depth;
        std::string text = items_text(element, pseudo, *pseudo.content.alt);
        quote_depth = depth;
        return text;
    }

    // Generated boxes resolved at this point of the walk.
    void resolve_generated(dom::Element const& element, GeneratedBox& box)
    {
        box.text = content_text(element, box.style);
        box.alt = alt_text(element, box.style);
    }

    std::string items_text(dom::Element const& element, ComputedStyle const& pseudo, std::vector<ContentItem> const& items)
    {
        QuotePairs const* const pairs = pseudo.quotes.get();
        auto const mark = [&](int depth, bool open) -> std::string {
            if (pairs) {
                if (pairs->empty())
                    return {};
                std::size_t const index = std::min(static_cast<std::size_t>(depth), pairs->size() - 1);
                return open ? (*pairs)[index].first : (*pairs)[index].second;
            }
            if (depth % 2 == 0)
                return open ? "“" : "”";
            return open ? "‘" : "’";
        };
        std::string text;
        for (ContentItem const& item : items) {
            switch (item.kind) {
            case ContentItem::Kind::String:
                text += item.text;
                break;
            case ContentItem::Kind::Attr:
                if (dom::Attr const* attribute = element.find_attribute(item.text))
                    text += attribute->value;
                else
                    text += item.fallback;
                break;
            case ContentItem::Kind::OpenQuote:
                text += mark(quote_depth, true);
                ++quote_depth;
                break;
            case ContentItem::Kind::CloseQuote:
                if (quote_depth > 0)
                    --quote_depth;
                text += mark(quote_depth, false);
                break;
            case ContentItem::Kind::NoOpenQuote:
                ++quote_depth;
                break;
            case ContentItem::Kind::NoCloseQuote:
                if (quote_depth > 0)
                    --quote_depth;
                break;
            case ContentItem::Kind::Counter: {
                // The innermost instance in scope; a counter nothing has
                // reset reads as the zero §12.4.3 would have put there.
                CounterInstance const* const instance = innermost_counter(item.text);
                text += format_counter(instance ? instance->value : 0, item.style, counter_flow(pseudo));
                break;
            }
            case ContentItem::Kind::Counters: {
                // Every instance in scope, outermost first, with the
                // separator between them. Instances that went out of scope
                // are off the stack already, so the stack IS the nesting.
                bool written = false;
                for (CounterInstance const& instance : counter_stack) {
                    if (instance.name != item.text)
                        continue;
                    if (written)
                        text += item.fallback;
                    text += format_counter(instance.value, item.style, counter_flow(pseudo));
                    written = true;
                }
                if (!written)
                    text += format_counter(0, item.style, counter_flow(pseudo));
                break;
            }
            }
        }
        return text;
    }

    // An element's generated boxes and ::first-letter, cascaded from the rules
    // compute_for matched for their targets (still in the scratch lists), each
    // inheriting from the element. The boxes are returned for the text they
    // show, which waits until the walk has stepped into the element, since a
    // pseudo-element is a child of it: the ::before before the children, the
    // ::after after them, the order the quotation marks want too.
    GeneratedContent* dress(dom::Element const& element, ComputedStyle& style)
    {
        GeneratedContent* generated = nullptr;
        if (style.display != Display::None && can_generate(element)) {
            std::optional<ComputedStyle> before;
            std::optional<ComputedStyle> after;
            if (!matched_rules[1].empty())
                before = cascade(1, element, style, false);
            if (!matched_rules[2].empty())
                after = cascade(2, element, style, false);
            bool const has_before = before && generates_box(*before);
            bool const has_after = after && generates_box(*after);
            // ::marker, for a list item rules style it.
            bool const has_marker = style.display == Display::ListItem && !matched_rules[6].empty();
            // ::backdrop needs no content: it is there with its element.
            std::optional<ComputedStyle> backdrop;
            if (!matched_rules[9].empty())
                backdrop = cascade(9, element, style, false);
            bool const has_backdrop = backdrop && backdrop->display != Display::None && backdrop->display != Display::Contents;
            if (has_before || has_after || has_marker || has_backdrop) {
                auto boxes = std::make_shared<GeneratedContent>();
                if (has_before)
                    boxes->before = GeneratedBox { std::move(*before), {}, {} };
                if (has_after)
                    boxes->after = GeneratedBox { std::move(*after), {}, {} };
                if (has_marker)
                    boxes->marker = GeneratedBox { cascade(6, element, style, false), {}, {} };
                if (has_backdrop)
                    boxes->backdrop = GeneratedBox { std::move(*backdrop), {}, {} };
                generated = boxes.get();
                style.generated = std::move(boxes);
            }
        }
        // ::first-letter addresses a block container's first line, so a flex
        // or grid container, a table box or a row is passed by. Layout decides
        // whether there is a first letter to dress; the style is ready either
        // way.
        if (is_block_container_display(style.display) && !matched_rules[3].empty())
            style.first_letter = std::make_shared<ComputedStyle const>(cascade(3, element, style, false));
        // ::first-line, the same way: a block container's.
        if (is_block_container_display(style.display) && !matched_rules[5].empty())
            style.first_line = std::make_shared<ComputedStyle const>(cascade(5, element, style, false));
        // ::placeholder addresses a field: an input that takes text, or a
        // textarea.
        if (!matched_rules[4].empty() && (element.is_html("input") || element.is_html("textarea")))
            style.placeholder = std::make_shared<ComputedStyle const>(cascade(4, element, style, false));
        if (!matched_rules[7].empty())
            style.control_track = std::make_shared<ComputedStyle const>(cascade(7, element, style, false));
        if (!matched_rules[8].empty())
            style.control_fill = std::make_shared<ComputedStyle const>(cascade(8, element, style, false));
        if (first_style_owners) {
            if (style.first_letter || style.first_line)
                first_style_owners->insert(&element);
            else if (!first_style_owners->empty())
                first_style_owners->erase(&element);
        }
        return generated;
    }

    // The counters and the quotation marks walked again over the styles as
    // they are kept, in tree order as resolve_tree walks them, with no
    // selector matched: each list item's number, and the text of each
    // generated box that reads them, made again. What an incremental
    // restyle does when an element's part in them changed, rather than
    // computing the whole document again.
    void recount(dom::Document const& document)
    {
        counter_stack.clear();
        counter_floor = 0;
        counter_depth = 0;
        display_none_depth = 0;
        quote_depth = 0;
        recount_tree(document);
    }

    void recount_tree(dom::Node const& node)
    {
        std::shared_ptr<GeneratedContent> generated;
        ComputedStyle* owner_style = nullptr;
        dom::Element const* owner = nullptr;
        bool hidden_subtree = false;
        bool style_contained = false;
        if (node.is_element()) {
            auto const& element = static_cast<dom::Element const&>(node);
            if (auto const it = map.find(&element); it != map.end()) {
                ComputedStyle& style = it->second;
                style_contained = scopes_counters(style);
                if (style.display == Display::None) {
                    hidden_subtree = true;
                    ++display_none_depth;
                }
                apply_counter_ops(style);
                if (style.generated && generated_counts(style)) {
                    generated = std::make_shared<GeneratedContent>(*style.generated);
                    owner_style = &style;
                    owner = &element;
                }
            }
        }
        std::size_t const scope = counter_stack.size();
        std::size_t const floor_outside = counter_floor;
        if (style_contained)
            counter_floor = scope;
        ++counter_depth;
        if (generated && generated->marker)
            resolve_generated(*owner, *generated->marker);
        if (generated && generated->before) {
            apply_counter_ops(generated->before->style);
            resolve_generated(*owner, *generated->before);
        }
        for (dom::Node const* child : dom::flat_children(node))
            recount_tree(*child);
        if (generated && generated->after) {
            apply_counter_ops(generated->after->style);
            resolve_generated(*owner, *generated->after);
        }
        if (generated)
            owner_style->generated = std::move(generated);
        --counter_depth;
        counter_stack.resize(scope);
        counter_floor = floor_outside;
        if (hidden_subtree)
            --display_none_depth;
    }

    void resolve_tree(dom::Node const& node, ComputedStyle const& parent_style)
    {
        ComputedStyle const* style_for_children = &parent_style;
        std::vector<std::uint32_t> offered;
        GeneratedContent* generated = nullptr;
        dom::Element const* owner = nullptr;
        bool hidden_subtree = false;
        bool style_contained = false;
        if (node.is_element()) {
            auto const& element = static_cast<dom::Element const&>(node);
            ComputedStyle style = compute_for(element, parent_style);
            style_contained = scopes_counters(style);
            bool const is_root = node.parent() && node.parent()->type() == dom::NodeType::Document;
            if (is_root)
                root_font_size = style.font_size, root_line = style.line_height, root_vertical = is_vertical(style.writing_mode); // rem, rlh and vi resolve against these
            // A box that is never generated does no counter work, and neither
            // does anything inside it (§12.4.3). visibility: hidden is not
            // that — a hidden box is generated and counts.
            if (style.display == Display::None) {
                hidden_subtree = true;
                ++display_none_depth;
            }
            apply_counter_ops(style);
            generated = dress(element, style);
            if (generated)
                owner = &element;
            auto const [it, inserted] = map.emplace(&element, std::move(style));
            (void)inserted;
            style_for_children = &it->second;
            offered = identifier_hashes(element);
            for (std::uint32_t const hash : offered)
                ancestors.push(hash);
        }
        // Everything from here down is inside this node: the instances the
        // pseudo-elements and the children make go out of scope together
        // when the walk comes back out, which is exactly §12.4.3's rule that
        // a counter covers its box's following siblings and no further.
        std::size_t const scope = counter_stack.size();
        std::size_t const floor_outside = counter_floor;
        if (style_contained)
            counter_floor = scope;
        ++counter_depth;
        // The marker comes first of all that is inside the item: its text
        // reads the counters as the item's own work left them.
        if (generated && generated->marker)
            resolve_generated(*owner, *generated->marker);
        if (generated && generated->before) {
            apply_counter_ops(generated->before->style);
            resolve_generated(*owner, *generated->before);
        }
        // What is drawn in the node's place: a host's shadow tree, a slot's
        // assigned nodes (the flat tree, css-scoping-1 §2.5).
        for (dom::Node const* child : dom::flat_children(node))
            resolve_tree(*child, *style_for_children);
        if (generated && generated->after) {
            apply_counter_ops(generated->after->style);
            resolve_generated(*owner, *generated->after);
        }
        --counter_depth;
        counter_stack.resize(scope);
        counter_floor = floor_outside;
        for (std::uint32_t const hash : offered)
            ancestors.pop(hash);
        if (hidden_subtree)
            --display_none_depth;
    }

    // The block-level box that holds this element's first formatted line,
    // when its own content is boxes rather than text: the first in-flow
    // block-level child, and only while nothing inline comes before it.
    dom::Element const* first_block_child(dom::Element const& element) const
    {
        for (dom::Node const* child : dom::flat_children(element)) {
            if (child->is_text()) {
                for (char const c : static_cast<dom::Text const*>(child)->data) {
                    if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f')
                        return nullptr; // the first line is this element's own
                }
                continue;
            }
            if (!child->is_element())
                continue;
            auto const* candidate = static_cast<dom::Element const*>(child);
            auto const it = map.find(candidate);
            if (it == map.end() || it->second.display == Display::None)
                continue;
            if (it->second.out_of_flow() || it->second.floating != Float::None)
                continue; // out of the flow: the first line is not its business
            if (!is_block_level_display(it->second.display))
                return nullptr;
            // Only a block container has a first line to hand the style on to.
            return is_block_container_display(it->second.display) ? candidate : nullptr;
        }
        return nullptr;
    }

    // CSS 2.1 §5.12.2: ::first-letter dresses the first letter of the
    // block's first formatted line, and when the block holds boxes rather
    // than text that line lives inside the first of them. The style is
    // handed down that chain until it reaches the box whose own content
    // starts the line; layout then takes it from there. `handed` (when
    // given) is told each element given a style it did not ask for.
    void hand_down_first_letters(dom::Node const& node,
        std::vector<std::pair<dom::Element const*, std::shared_ptr<ComputedStyle const>>>* handed = nullptr)
    {
        if (node.is_element()) {
            auto const& element = static_cast<dom::Element const&>(node);
            auto const it = map.find(&element);
            if (it != map.end() && it->second.first_letter) {
                std::shared_ptr<ComputedStyle const> const letter = it->second.first_letter;
                for (dom::Element const* target = first_block_child(element); target;) {
                    auto const child = map.find(target);
                    if (child == map.end() || child->second.first_letter)
                        break;
                    child->second.first_letter = letter;
                    if (handed)
                        handed->emplace_back(target, letter);
                    target = first_block_child(*target);
                }
            }
            // ::first-line goes down the same chain (css-pseudo-4 §2.3.1).
            if (it != map.end() && it->second.first_line) {
                std::shared_ptr<ComputedStyle const> const line = it->second.first_line;
                for (dom::Element const* target = first_block_child(element); target;) {
                    auto const child = map.find(target);
                    if (child == map.end() || child->second.first_line)
                        break;
                    child->second.first_line = line;
                    if (handed)
                        handed->emplace_back(target, line);
                    target = first_block_child(*target);
                }
            }
        }
        for (dom::Node const* child : dom::flat_children(node))
            hand_down_first_letters(*child, handed);
    }

    // ::first-line's fictional tag sequence (css-pseudo-4 §2.3.1): an inline
    // element on a block's first line inherits from ::first-line, so it has
    // a style there of its own — cascaded again with that parent, em units
    // and all — kept as its first_line. Its inline children take theirs from
    // it; a block-level or atomic box starts again. An inline element under
    // no such block holds none.
    void give_first_line_styles(dom::Node const& node, ComputedStyle const* parent_line)
    {
        for (dom::Node const* child : dom::flat_children(node)) {
            if (!child->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*child);
            auto const it = map.find(&element);
            if (it == map.end())
                continue;
            ComputedStyle& style = it->second;
            ComputedStyle const* child_line = nullptr;
            if (style.display == Display::Contents) {
                child_line = parent_line;
            } else if (style.display == Display::Inline && !style.out_of_flow() && style.floating == Float::None) {
                if (parent_line) {
                    ComputedStyle line = compute_for(element, *parent_line);
                    // Its background is its own: what inherits from
                    // ::first-line are the properties that pass down to text
                    // (css-pseudo-4 §2.3.1), and even background: inherit
                    // takes the element's real parent's.
                    line.background_color = style.background_color;
                    line.background_color_current = style.background_color_current;
                    line.background_images = style.background_images;
                    line.background_repeats = style.background_repeats;
                    line.background_positions = style.background_positions;
                    line.background_sizes = style.background_sizes;
                    line.background_origins = style.background_origins;
                    line.background_clips = style.background_clips;
                    line.background_blends = style.background_blends;
                    // An equal one stays the object it was.
                    if (!style.first_line || first_style_difference(*style.first_line, line)) {
                        style.first_line = std::make_shared<ComputedStyle const>(std::move(line));
                        ++first_lines_replaced;
                    }
                } else if (style.first_line) {
                    style.first_line.reset();
                    ++first_lines_replaced;
                }
                child_line = style.first_line.get();
            } else if (is_block_container_display(style.display)) {
                child_line = style.first_line.get();
            }
            give_first_line_styles(element, child_line);
        }
    }

    // After an update: the handed-down styles of the elements it did not
    // compute again are taken back (one it computed holds its own, which
    // is never another element's), and the styles handed down anew, as a
    // whole resolution hands them.
    void hand_down_first_letters_again(dom::Document const& document,
        std::vector<std::pair<dom::Element const*, std::shared_ptr<ComputedStyle const>>>& handed)
    {
        for (auto const& [target, letter] : handed) {
            auto const it = map.find(target);
            if (it != map.end() && it->second.first_letter == letter)
                it->second.first_letter.reset();
            if (it != map.end() && it->second.first_line == letter)
                it->second.first_line.reset();
        }
        std::vector<std::pair<dom::Element const*, std::shared_ptr<ComputedStyle const>>> before = std::move(handed);
        handed.clear();
        hand_down_first_letters(document, &handed);
        // An element handed another style than it held, or one for the first
        // time, or none any more, was not computed again and carries no mark,
        // yet the boxes laid out from it are not the ones it makes now (its
        // first letter is a run of its own, its first line has a style).
        std::vector<std::pair<dom::Element const*, std::shared_ptr<ComputedStyle const>>> after = handed;
        std::sort(before.begin(), before.end());
        std::sort(after.begin(), after.end());
        if (before != after)
            ++first_lines_replaced;
    }

    // The inherited properties, named once for the two things done with
    // them: a child takes them from its parent, and a restyle compares an
    // element's before and after by them to learn whether its children
    // inherit anything new. SVG's painting properties are all inherited but
    // the two stop ones (SVG 2 §13): a fill set on an <svg> or on an HTML box
    // around it reaches the shapes inside, as an icon's `fill: currentcolor`
    // does.
    using InheritedFields = StyleFields<&ComputedStyle::color, &ComputedStyle::font_size, &ComputedStyle::font_weight,
        &ComputedStyle::font_stretch, &ComputedStyle::font_style, &ComputedStyle::font_family, &ComputedStyle::line_height,
        &ComputedStyle::direction, &ComputedStyle::writing_mode, &ComputedStyle::text_orientation, &ComputedStyle::text_align,
        &ComputedStyle::text_align_blocks, &ComputedStyle::text_align_last, &ComputedStyle::text_justify, &ComputedStyle::letter_spacing,
        &ComputedStyle::word_spacing, &ComputedStyle::text_indent, &ComputedStyle::white_space, &ComputedStyle::text_wrap_style, &ComputedStyle::text_box_edge, &ComputedStyle::line_fit_edge,
        &ComputedStyle::dominant_baseline, &ComputedStyle::accent_color, &ComputedStyle::caret_color,
        &ComputedStyle::caret_text_color, &ComputedStyle::text_fill_color,
        &ComputedStyle::text_stroke_color, &ComputedStyle::text_stroke_width, &ComputedStyle::word_break,
        &ComputedStyle::hyphens, &ComputedStyle::hyphenate_character, &ComputedStyle::line_break,
        &ComputedStyle::overflow_wrap, &ComputedStyle::font_kerning, &ComputedStyle::font_synthesis_weight,
        &ComputedStyle::font_synthesis_style, &ComputedStyle::font_synthesis_small_caps,
        &ComputedStyle::font_synthesis_position, &ComputedStyle::font_feature_settings, &ComputedStyle::font_variation_settings, &ComputedStyle::font_variant, &ComputedStyle::font_language_override,
        &ComputedStyle::language, &ComputedStyle::text_transform, &ComputedStyle::text_shadow, &ComputedStyle::list_style_type,
        &ComputedStyle::list_style_position, &ComputedStyle::list_style_image, &ComputedStyle::quotes, &ComputedStyle::custom, &ComputedStyle::visibility,
        &ComputedStyle::pointer_events, &ComputedStyle::pointer_events_keyword, &ComputedStyle::image_rendering, &ComputedStyle::image_orientation_none, &ComputedStyle::image_resolution, &ComputedStyle::cursor, &ComputedStyle::inert, &ComputedStyle::border_collapse, &ComputedStyle::border_spacing_horizontal,
        &ComputedStyle::border_spacing_vertical, &ComputedStyle::caption_side, &ComputedStyle::empty_cells,
        &ComputedStyle::fill, &ComputedStyle::stroke, &ComputedStyle::fill_opacity, &ComputedStyle::stroke_opacity,
        &ComputedStyle::stroke_width, &ComputedStyle::fill_rule, &ComputedStyle::stroke_linecap,
        &ComputedStyle::stroke_linejoin, &ComputedStyle::stroke_miterlimit, &ComputedStyle::stroke_dasharray,
        &ComputedStyle::stroke_dashoffset, &ComputedStyle::clip_rule, &ComputedStyle::color_interpolation,
        &ComputedStyle::color_interpolation_filters, &ComputedStyle::shape_rendering, &ComputedStyle::text_rendering,
        &ComputedStyle::text_anchor, &ComputedStyle::paint_order, &ComputedStyle::marker_start, &ComputedStyle::marker_mid,
        &ComputedStyle::marker_end, &ComputedStyle::undisplayed, &ComputedStyle::text_underline_offset,
        &ComputedStyle::text_underline_position, &ComputedStyle::text_decoration_skip_ink, &ComputedStyle::text_decoration_skip_spaces, &ComputedStyle::text_emphasis,
        &ComputedStyle::text_emphasis_color, &ComputedStyle::text_emphasis_position, &ComputedStyle::ruby_align, &ComputedStyle::ruby_merge,
        &ComputedStyle::ruby_overhang, &ComputedStyle::ruby_position, &ComputedStyle::block_ellipsis, &ComputedStyle::orphans,
        &ComputedStyle::widows, &ComputedStyle::color_scheme, &ComputedStyle::dark_scheme>;

    // Inherited properties flow in from the parent; the rest start at
    // their initial values.
    static ComputedStyle inherited_from(ComputedStyle const& parent)
    {
        ComputedStyle style;
        InheritedFields::copy(style, parent);
        style.decorations = propagated_decorations(parent);
        // justify-items starts as `legacy`: the parent's value where that
        // carries the word (css-align-3 §6.3).
        if (parent.justify_items_word.legacy)
            copy_alignment(style, parent, AlignmentProperty::JustifyItems);
        return style;
    }

    // css-text-decor-4 §2.1: what a box's in-flow children are decorated
    // with: what reached the box, and then the box's own decoration, in its
    // color (currentColor its own), style, thickness, and underline offset
    // and position — a descendant's own values for those never change a
    // line an ancestor draws.
    static std::shared_ptr<std::vector<Decoration> const> propagated_decorations(ComputedStyle const& box)
    {
        std::optional<Decoration> const own = box.own_decoration();
        if (!own)
            return box.decorations;
        std::vector<Decoration> list = box.decorations ? *box.decorations : std::vector<Decoration> {};
        list.push_back(*own);
        return std::make_shared<std::vector<Decoration> const>(std::move(list));
    }

    // --- The CSS-wide keywords --------------------------------------------------

    // inherit takes the parent's computed value, initial the property's
    // initial value, unset one or the other by whether the property
    // inherits; revert, with no user sheet to revert to, reads as unset.
    enum class Wide {
        Inherit,
        Initial,
        Unset,
    };

    static std::optional<Wide> wide_keyword(std::vector<ComponentValue const*> const& values)
    {
        if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
            return std::nullopt;
        std::string_view const keyword = values[0]->token().value;
        if (ascii_ci_equals(keyword, "inherit"))
            return Wide::Inherit;
        if (ascii_ci_equals(keyword, "initial"))
            return Wide::Initial;
        if (ascii_ci_equals(keyword, "unset") || ascii_ci_equals(keyword, "revert")
            || ascii_ci_equals(keyword, "revert-layer") || ascii_ci_equals(keyword, "revert-rule"))
            return Wide::Unset;
        return std::nullopt;
    }

    // The cascade-dependent keywords (css-cascade-5 §7.3.4 to §7.3.6): which
    // of them a value is, when it is one and nothing else. They read as
    // unset wherever there is no cascade to roll back.
    enum class Rollback : std::uint8_t {
        None,
        Origin, // revert
        Layer, // revert-layer
        Rule, // revert-rule
    };

    static Rollback rollback_keyword(std::vector<ComponentValue> const& values)
    {
        ComponentValue const* only = nullptr;
        for (ComponentValue const& value : values) {
            if (value.is_token(Token::Type::Whitespace))
                continue;
            if (only)
                return Rollback::None;
            only = &value;
        }
        if (!only || !only->is_token(Token::Type::Ident))
            return Rollback::None;
        std::string_view const keyword = only->token().value;
        if (keyword.size() < 6 || (keyword[0] != 'r' && keyword[0] != 'R'))
            return Rollback::None;
        if (ascii_ci_equals(keyword, "revert"))
            return Rollback::Origin;
        if (ascii_ci_equals(keyword, "revert-layer"))
            return Rollback::Layer;
        if (ascii_ci_equals(keyword, "revert-rule"))
            return Rollback::Rule;
        return Rollback::None;
    }

    // A property the keywords can copy: its members, and whether it
    // inherits. A shorthand copies every longhand it holds.
    struct PropertyCopy {
        std::string_view name;
        bool inherited;
        void (*copy)(ComputedStyle& to, ComputedStyle const& from);
        // Which border sides' colors the property carries: their "set"
        // flags follow the copy (a parent's color is a color of its own;
        // an initial one is currentColor).
        unsigned border_colors; // bits: 1 top, 2 right, 4 bottom, 8 left
    };

    // One of SVG's rarely written properties copied, the others kept.
    template<auto Member>
    static void copy_svg_geometry(ComputedStyle& to, ComputedStyle const& from)
    {
        edit_svg_geometry(to, [&](SvgGeometry& geometry) { geometry.*Member = from.svg_geometry().*Member; });
    }
    // One animation-* or transition-* list copied, the others kept.
    template<auto Member>
    static void copy_animation_list(ComputedStyle& to, ComputedStyle const& from)
    {
        AnimationLists lists = animation_lists_of(to.animation);
        lists.*Member = animation_lists_of(from.animation).*Member;
        to.animation = std::make_shared<AnimationLists const>(std::move(lists));
    }
    template<auto Member>
    static void copy_transition_list(ComputedStyle& to, ComputedStyle const& from)
    {
        TransitionLists lists = to.transition ? *to.transition : TransitionLists {};
        lists.*Member = (from.transition ? *from.transition : TransitionLists {}).*Member;
        to.transition = std::make_shared<TransitionLists const>(std::move(lists));
    }

    // The properties kept in files of their own beside the table's.
    static std::vector<PropertyCopy> with_modules(std::vector<PropertyCopy> table)
    {
        for (ScrollPropertyCopy const& property : scroll_property_copies())
            table.push_back({ property.name, false, property.copy, 0 });
        for (OverflowPropertyCopy const& property : overflow_property_copies())
            table.push_back({ property.name, property.inherited, property.copy, 0 });
        for (TextDecorPropertyCopy const& property : text_decor_property_copies())
            table.push_back({ property.name, property.inherited, property.copy, 0 });
        for (AnchorPropertyCopy const& property : anchor_property_copies())
            table.push_back({ property.name, property.inherited, property.copy, 0 });
        // Each timeline property by itself: the others keep what they have.
        using T = TimelineStyle;
        auto const edit = [](ComputedStyle& to, ComputedStyle const& from, void (*take)(T&, T const&)) {
            static T const initial;
            T next = to.timelines ? *to.timelines : initial;
            take(next, from.timelines ? *from.timelines : initial);
            to.timelines = next == initial ? nullptr : std::make_shared<T const>(std::move(next));
        };
        static_cast<void>(edit);
#define SASHFOLD_TIMELINE_COPY(NAME, BODY) \
    table.push_back({ NAME, false, +[](ComputedStyle& to, ComputedStyle const& from) { \
        static T const initial; \
        T next = to.timelines ? *to.timelines : initial; \
        T const& have = from.timelines ? *from.timelines : initial; \
        BODY; \
        to.timelines = next == initial ? nullptr : std::make_shared<T const>(std::move(next)); }, 0 })
        SASHFOLD_TIMELINE_COPY("scroll-timeline-name", next.scroll_names = have.scroll_names);
        SASHFOLD_TIMELINE_COPY("scroll-timeline-axis", next.scroll_axes = have.scroll_axes);
        SASHFOLD_TIMELINE_COPY("scroll-timeline", next.scroll_names = have.scroll_names; next.scroll_axes = have.scroll_axes);
        SASHFOLD_TIMELINE_COPY("view-timeline-name", next.view_names = have.view_names);
        SASHFOLD_TIMELINE_COPY("view-timeline-axis", next.view_axes = have.view_axes);
        SASHFOLD_TIMELINE_COPY("view-timeline-inset", next.view_insets = have.view_insets);
        SASHFOLD_TIMELINE_COPY("view-timeline", next.view_names = have.view_names; next.view_axes = have.view_axes; next.view_insets = have.view_insets);
        SASHFOLD_TIMELINE_COPY("timeline-scope", next.scope = have.scope; next.scope_all = have.scope_all);
#undef SASHFOLD_TIMELINE_COPY
        table.push_back({ "animation-timeline", false, &copy_animation_list<&AnimationLists::timelines>, 0 });
        table.push_back({ "animation-range-start", false, &copy_animation_list<&AnimationLists::range_starts>, 0 });
        table.push_back({ "animation-range-end", false, &copy_animation_list<&AnimationLists::range_ends>, 0 });
        return table;
    }

    static std::vector<PropertyCopy> const& property_copies()
    {
        using S = ComputedStyle;
        static std::vector<PropertyCopy> const table = with_modules({
            { "display", false,
                [](S& to, S const& from) {
                    to.display = from.display;
                    to.grid_lanes = from.grid_lanes;
                    to.ruby_role = from.ruby_role;
                },
                0 },
            { "width", false, [](S& to, S const& from) { to.width = from.width; }, 0 },
            { "height", false, [](S& to, S const& from) { to.height = from.height; }, 0 },
            { "min-width", false, [](S& to, S const& from) { to.min_width = from.min_width; }, 0 },
            { "max-width", false, [](S& to, S const& from) { to.max_width = from.max_width; }, 0 },
            { "min-height", false, [](S& to, S const& from) { to.min_height = from.min_height; }, 0 },
            { "max-height", false, [](S& to, S const& from) { to.max_height = from.max_height; }, 0 },
            { "margin-top", false, [](S& to, S const& from) { to.margin_top = from.margin_top; }, 0 },
            { "margin-right", false, [](S& to, S const& from) { to.margin_right = from.margin_right; }, 0 },
            { "margin-bottom", false, [](S& to, S const& from) { to.margin_bottom = from.margin_bottom; }, 0 },
            { "margin-left", false, [](S& to, S const& from) { to.margin_left = from.margin_left; }, 0 },
            { "margin", false,
                [](S& to, S const& from) {
                    to.margin_top = from.margin_top;
                    to.margin_right = from.margin_right;
                    to.margin_bottom = from.margin_bottom;
                    to.margin_left = from.margin_left;
                },
                0 },
            { "padding-top", false, [](S& to, S const& from) { to.padding_top = from.padding_top; }, 0 },
            { "padding-right", false, [](S& to, S const& from) { to.padding_right = from.padding_right; }, 0 },
            { "padding-bottom", false, [](S& to, S const& from) { to.padding_bottom = from.padding_bottom; }, 0 },
            { "padding-left", false, [](S& to, S const& from) { to.padding_left = from.padding_left; }, 0 },
            { "padding", false,
                [](S& to, S const& from) {
                    to.padding_top = from.padding_top;
                    to.padding_right = from.padding_right;
                    to.padding_bottom = from.padding_bottom;
                    to.padding_left = from.padding_left;
                },
                0 },
            { "border-top", false, [](S& to, S const& from) { to.border_top = from.border_top; }, 1 },
            { "border-right", false, [](S& to, S const& from) { to.border_right = from.border_right; }, 2 },
            { "border-bottom", false, [](S& to, S const& from) { to.border_bottom = from.border_bottom; }, 4 },
            { "border-left", false, [](S& to, S const& from) { to.border_left = from.border_left; }, 8 },
            { "border", false,
                [](S& to, S const& from) {
                    to.border_top = from.border_top;
                    to.border_right = from.border_right;
                    to.border_bottom = from.border_bottom;
                    to.border_left = from.border_left;
                    to.border_image = from.border_image;
                },
                15 },
            { "border-top-width", false, [](S& to, S const& from) { to.border_top.width = from.border_top.width; }, 0 },
            { "outline", false, [](S& to, S const& from) { to.outline = from.outline; }, 0 },
            { "outline-style", false, [](S& to, S const& from) { to.outline.style = from.outline.style; to.outline.automatic = from.outline.automatic; }, 0 },
            { "outline-width", false, [](S& to, S const& from) { to.outline.width = from.outline.width; }, 0 },
            { "outline-color", false, [](S& to, S const& from) { to.outline.color = from.outline.color; to.outline.current_color = from.outline.current_color; }, 0 },
            { "outline-offset", false, [](S& to, S const& from) { to.outline.offset = from.outline.offset; }, 0 },
            { "box-shadow", false, [](S& to, S const& from) { to.box_shadow = from.box_shadow; }, 0 },
            { "text-shadow", true, [](S& to, S const& from) { to.text_shadow = from.text_shadow; }, 0 },
            { "border-right-width", false, [](S& to, S const& from) { to.border_right.width = from.border_right.width; }, 0 },
            { "border-bottom-width", false, [](S& to, S const& from) { to.border_bottom.width = from.border_bottom.width; }, 0 },
            { "border-left-width", false, [](S& to, S const& from) { to.border_left.width = from.border_left.width; }, 0 },
            { "border-width", false,
                [](S& to, S const& from) {
                    to.border_top.width = from.border_top.width;
                    to.border_right.width = from.border_right.width;
                    to.border_bottom.width = from.border_bottom.width;
                    to.border_left.width = from.border_left.width;
                },
                0 },
            { "border-top-left-radius", false,
                [](S& to, S const& from) { to.border_top_left_radius = from.border_top_left_radius; }, 0 },
            { "border-top-right-radius", false,
                [](S& to, S const& from) { to.border_top_right_radius = from.border_top_right_radius; }, 0 },
            { "border-bottom-right-radius", false,
                [](S& to, S const& from) { to.border_bottom_right_radius = from.border_bottom_right_radius; }, 0 },
            { "border-bottom-left-radius", false,
                [](S& to, S const& from) { to.border_bottom_left_radius = from.border_bottom_left_radius; }, 0 },
            { "border-radius", false,
                [](S& to, S const& from) {
                    to.border_top_left_radius = from.border_top_left_radius;
                    to.border_top_right_radius = from.border_top_right_radius;
                    to.border_bottom_right_radius = from.border_bottom_right_radius;
                    to.border_bottom_left_radius = from.border_bottom_left_radius;
                },
                0 },
            { "border-top-style", false, [](S& to, S const& from) { to.border_top.style = from.border_top.style; }, 0 },
            { "border-right-style", false, [](S& to, S const& from) { to.border_right.style = from.border_right.style; }, 0 },
            { "border-bottom-style", false, [](S& to, S const& from) { to.border_bottom.style = from.border_bottom.style; }, 0 },
            { "border-left-style", false, [](S& to, S const& from) { to.border_left.style = from.border_left.style; }, 0 },
            { "border-style", false,
                [](S& to, S const& from) {
                    to.border_top.style = from.border_top.style;
                    to.border_right.style = from.border_right.style;
                    to.border_bottom.style = from.border_bottom.style;
                    to.border_left.style = from.border_left.style;
                },
                0 },
            { "border-top-color", false, [](S& to, S const& from) { to.border_top.color = from.border_top.color; }, 1 },
            { "border-right-color", false, [](S& to, S const& from) { to.border_right.color = from.border_right.color; }, 2 },
            { "border-bottom-color", false, [](S& to, S const& from) { to.border_bottom.color = from.border_bottom.color; }, 4 },
            { "border-left-color", false, [](S& to, S const& from) { to.border_left.color = from.border_left.color; }, 8 },
            { "border-color", false,
                [](S& to, S const& from) {
                    to.border_top.color = from.border_top.color;
                    to.border_right.color = from.border_right.color;
                    to.border_bottom.color = from.border_bottom.color;
                    to.border_left.color = from.border_left.color;
                },
                15 },
            { "float", false, [](S& to, S const& from) { to.floating = from.floating; }, 0 },
            { "clear", false, [](S& to, S const& from) { to.clear = from.clear; }, 0 },
            { "box-sizing", false, [](S& to, S const& from) { to.box_sizing = from.box_sizing; }, 0 },
            { "appearance", false, [](S& to, S const& from) { to.appearance = from.appearance; }, 0 },
            { "-webkit-appearance", false, [](S& to, S const& from) { to.appearance = from.appearance; }, 0 },
            { "aspect-ratio", false, [](S& to, S const& from) { to.aspect_ratio = from.aspect_ratio; }, 0 },
            { "object-fit", false, [](S& to, S const& from) { to.object_fit = from.object_fit; }, 0 },
            { "object-position", false,
                [](S& to, S const& from) {
                    to.object_position_x = from.object_position_x;
                    to.object_position_y = from.object_position_y;
                },
                0 },
            { "object-view-box", false, [](S& to, S const& from) { to.object_view_box = from.object_view_box; }, 0 },
            { "image-rendering", true, [](S& to, S const& from) { to.image_rendering = from.image_rendering; }, 0 },
            { "image-orientation", true, [](S& to, S const& from) { to.image_orientation_none = from.image_orientation_none; }, 0 },
            { "image-resolution", true, [](S& to, S const& from) { to.image_resolution = from.image_resolution; }, 0 },
            { "overflow", false,
                [](S& to, S const& from) {
                    to.overflow = from.overflow;
                    to.overflow_x = from.overflow_x;
                    to.overflow_y = from.overflow_y;
                },
                0 },
            { "overflow-x", false,
                [](S& to, S const& from) { to.overflow = from.overflow; to.overflow_x = from.overflow_x; }, 0 },
            { "overflow-y", false,
                [](S& to, S const& from) { to.overflow = from.overflow; to.overflow_y = from.overflow_y; }, 0 },
            { "position", false, [](S& to, S const& from) { to.position = from.position; }, 0 },
            { "top", false, [](S& to, S const& from) { to.top = from.top; }, 0 },
            { "right", false, [](S& to, S const& from) { to.right = from.right; }, 0 },
            { "bottom", false, [](S& to, S const& from) { to.bottom = from.bottom; }, 0 },
            { "left", false, [](S& to, S const& from) { to.left = from.left; }, 0 },
            { "inset", false,
                [](S& to, S const& from) {
                    to.top = from.top;
                    to.right = from.right;
                    to.bottom = from.bottom;
                    to.left = from.left;
                },
                0 },
            { "z-index", false, [](S& to, S const& from) { to.z_index = from.z_index; }, 0 },
            { "visibility", true, [](S& to, S const& from) { to.visibility = from.visibility; }, 0 },
            { "pointer-events", true, [](S& to, S const& from) { to.pointer_events = from.pointer_events; to.pointer_events_keyword = from.pointer_events_keyword; }, 0 },
            { "cursor", true, [](S& to, S const& from) { to.cursor = from.cursor; }, 0 },
            { "user-select", false, [](S& to, S const& from) { to.user_select = from.user_select; }, 0 },
            { "-webkit-user-select", false, [](S& to, S const& from) { to.user_select = from.user_select; }, 0 },
            { "interactivity", true, [](S& to, S const& from) { to.inert = from.inert; }, 0 },
            { "opacity", false, [](S& to, S const& from) { to.opacity = from.opacity; }, 0 },
            { "filter", false, [](S& to, S const& from) { to.filter = from.filter; }, 0 },
            { "-webkit-filter", false, [](S& to, S const& from) { to.filter = from.filter; }, 0 },
            { "backdrop-filter", false, [](S& to, S const& from) { to.backdrop_filter = from.backdrop_filter; }, 0 },
            { "-webkit-backdrop-filter", false, [](S& to, S const& from) { to.backdrop_filter = from.backdrop_filter; }, 0 },
            { "clip-path", false, [](S& to, S const& from) { to.clip_path = from.clip_path; }, 0 },
            { "clip", false, [](S& to, S const& from) { to.clip = from.clip; }, 0 },
            { "-webkit-clip-path", false, [](S& to, S const& from) { to.clip_path = from.clip_path; }, 0 },
            { "mask-image", false, &copy_mask_list<&Masks::images>, 0 },
            { "-webkit-mask-image", false, &copy_mask_list<&Masks::images>, 0 },
            { "mask-mode", false, &copy_mask_list<&Masks::modes>, 0 },
            { "mask-repeat", false, &copy_mask_list<&Masks::repeats>, 0 },
            { "-webkit-mask-repeat", false, &copy_mask_list<&Masks::repeats>, 0 },
            { "mask-position", false, &copy_mask_list<&Masks::positions>, 0 },
            { "-webkit-mask-position", false, &copy_mask_list<&Masks::positions>, 0 },
            { "mask-size", false, &copy_mask_list<&Masks::sizes>, 0 },
            { "-webkit-mask-size", false, &copy_mask_list<&Masks::sizes>, 0 },
            { "mask-origin", false, &copy_mask_list<&Masks::origins>, 0 },
            { "-webkit-mask-origin", false, &copy_mask_list<&Masks::origins>, 0 },
            { "mask-clip", false, &copy_mask_list<&Masks::clips>, 0 },
            { "-webkit-mask-clip", false, &copy_mask_list<&Masks::clips>, 0 },
            { "mask-composite", false, &copy_mask_list<&Masks::composites>, 0 },
            { "-webkit-mask-composite", false, &copy_mask_list<&Masks::composites>, 0 },
            { "mask", false, [](S& to, S const& from) { to.mask = from.mask; }, 0 },
            { "-webkit-mask", false, [](S& to, S const& from) { to.mask = from.mask; }, 0 },
            { "isolation", false, [](S& to, S const& from) { to.isolate = from.isolate; }, 0 },
            { "shape-outside", false,
                [](S& to, S const& from) {
                    ShapeOutside const initial;
                    ShapeOutside const& given = from.shape_outside ? *from.shape_outside : initial;
                    edit_shape_outside(to, [&](ShapeOutside& s) {
                        s.shape = given.shape;
                        s.image = given.image;
                    });
                },
                0 },
            { "shape-margin", false,
                [](S& to, S const& from) {
                    LengthPercent const margin = from.shape_outside ? from.shape_outside->margin : LengthPercent::px(0);
                    edit_shape_outside(to, [&](ShapeOutside& s) { s.margin = margin; });
                },
                0 },
            { "shape-image-threshold", false,
                [](S& to, S const& from) {
                    float const threshold = from.shape_outside ? from.shape_outside->threshold : 0;
                    edit_shape_outside(to, [&](ShapeOutside& s) { s.threshold = threshold; });
                },
                0 },
            { "mix-blend-mode", false, [](S& to, S const& from) { to.mix_blend = from.mix_blend; }, 0 },
            { "background-blend-mode", false, [](S& to, S const& from) { to.background_blends = from.background_blends; }, 0 },
            { "accent-color", true, [](S& to, S const& from) { to.accent_color = from.accent_color; }, 0 },
            { "caret-color", true,
                [](S& to, S const& from) {
                    to.caret_color = from.caret_color;
                    to.caret_text_color = from.caret_text_color;
                },
                0 },
            { "-webkit-text-fill-color", true, [](S& to, S const& from) { to.text_fill_color = from.text_fill_color; }, 0 },
            { "-webkit-text-stroke-color", true, [](S& to, S const& from) { to.text_stroke_color = from.text_stroke_color; }, 0 },
            { "-webkit-text-stroke-width", true, [](S& to, S const& from) { to.text_stroke_width = from.text_stroke_width; }, 0 },
            { "-webkit-text-stroke", true,
                [](S& to, S const& from) {
                    to.text_stroke_color = from.text_stroke_color;
                    to.text_stroke_width = from.text_stroke_width;
                },
                0 },
            { "perspective", false, [](S& to, S const& from) { to.perspective = from.perspective; }, 0 },
            { "contain", false, [](S& to, S const& from) { to.contain = from.contain; }, 0 },
            { "content-visibility", false, [](S& to, S const& from) { to.content_visibility = from.content_visibility; }, 0 },
            { "contain-intrinsic-width", false, [](S& to, S const& from) { to.contain_intrinsic_width = from.contain_intrinsic_width; }, 0 },
            { "contain-intrinsic-height", false, [](S& to, S const& from) { to.contain_intrinsic_height = from.contain_intrinsic_height; }, 0 },
            { "contain-intrinsic-size", false,
                [](S& to, S const& from) {
                    to.contain_intrinsic_width = from.contain_intrinsic_width;
                    to.contain_intrinsic_height = from.contain_intrinsic_height;
                },
                0 },
            { "container-type", false, [](S& to, S const& from) { to.container_type = from.container_type; }, 0 },
            { "container-name", false, [](S& to, S const& from) { to.container_names = from.container_names; }, 0 },
            { "container", false,
                [](S& to, S const& from) {
                    to.container_type = from.container_type;
                    to.container_names = from.container_names;
                },
                0 },
            { "will-change", false,
                [](S& to, S const& from) {
                    to.will_change = from.will_change;
                    to.will_change_stacks = from.will_change_stacks;
                    to.will_change_contains = from.will_change_contains;
                },
                0 },
            // SVG's painting properties.
            { "fill", true, [](S& to, S const& from) { to.fill = from.fill; }, 0 },
            { "stroke", true, [](S& to, S const& from) { to.stroke = from.stroke; }, 0 },
            { "fill-opacity", true, [](S& to, S const& from) { to.fill_opacity = from.fill_opacity; }, 0 },
            { "stroke-opacity", true, [](S& to, S const& from) { to.stroke_opacity = from.stroke_opacity; }, 0 },
            { "stroke-width", true, [](S& to, S const& from) { to.stroke_width = from.stroke_width; }, 0 },
            { "fill-rule", true, [](S& to, S const& from) { to.fill_rule = from.fill_rule; }, 0 },
            { "stroke-linecap", true, [](S& to, S const& from) { to.stroke_linecap = from.stroke_linecap; }, 0 },
            { "stroke-linejoin", true, [](S& to, S const& from) { to.stroke_linejoin = from.stroke_linejoin; }, 0 },
            { "stroke-miterlimit", true,
                [](S& to, S const& from) { to.stroke_miterlimit = from.stroke_miterlimit; }, 0 },
            { "stroke-dasharray", true, [](S& to, S const& from) { to.stroke_dasharray = from.stroke_dasharray; },
                0 },
            { "stroke-dashoffset", true,
                [](S& to, S const& from) { to.stroke_dashoffset = from.stroke_dashoffset; }, 0 },
            { "stop-color", false, [](S& to, S const& from) { to.stop_color = from.stop_color; }, 0 },
            { "stop-opacity", false, [](S& to, S const& from) { to.stop_opacity = from.stop_opacity; }, 0 },
            { "clip-rule", true, [](S& to, S const& from) { to.clip_rule = from.clip_rule; }, 0 },
            { "color-interpolation", true, [](S& to, S const& from) { to.color_interpolation = from.color_interpolation; }, 0 },
            { "color-interpolation-filters", true,
                [](S& to, S const& from) { to.color_interpolation_filters = from.color_interpolation_filters; }, 0 },
            { "shape-rendering", true, [](S& to, S const& from) { to.shape_rendering = from.shape_rendering; }, 0 },
            { "text-rendering", true, [](S& to, S const& from) { to.text_rendering = from.text_rendering; }, 0 },
            { "text-anchor", true, [](S& to, S const& from) { to.text_anchor = from.text_anchor; }, 0 },
            { "paint-order", true, [](S& to, S const& from) { to.paint_order = from.paint_order; }, 0 },
            { "marker-start", true, [](S& to, S const& from) { to.marker_start = from.marker_start; }, 0 },
            { "marker-mid", true, [](S& to, S const& from) { to.marker_mid = from.marker_mid; }, 0 },
            { "marker-end", true, [](S& to, S const& from) { to.marker_end = from.marker_end; }, 0 },
            { "marker", true,
                [](S& to, S const& from) {
                    to.marker_start = from.marker_start;
                    to.marker_mid = from.marker_mid;
                    to.marker_end = from.marker_end;
                },
                0 },
            { "cx", false, &copy_svg_geometry<&SvgGeometry::cx>, 0 },
            { "cy", false, &copy_svg_geometry<&SvgGeometry::cy>, 0 },
            { "r", false, &copy_svg_geometry<&SvgGeometry::r>, 0 },
            { "rx", false, &copy_svg_geometry<&SvgGeometry::rx>, 0 },
            { "ry", false, &copy_svg_geometry<&SvgGeometry::ry>, 0 },
            { "x", false, &copy_svg_geometry<&SvgGeometry::x>, 0 },
            { "y", false, &copy_svg_geometry<&SvgGeometry::y>, 0 },
            { "d", false, &copy_svg_geometry<&SvgGeometry::d>, 0 },
            { "flood-color", false,
                [](S& to, S const& from) {
                    edit_svg_geometry(to, [&](SvgGeometry& g) {
                        g.flood_color = from.svg_geometry().flood_color;
                        g.flood_color_current = from.svg_geometry().flood_color_current;
                    });
                },
                0 },
            { "flood-opacity", false, &copy_svg_geometry<&SvgGeometry::flood_opacity>, 0 },
            { "lighting-color", false,
                [](S& to, S const& from) {
                    edit_svg_geometry(to, [&](SvgGeometry& g) {
                        g.lighting_color = from.svg_geometry().lighting_color;
                        g.lighting_color_current = from.svg_geometry().lighting_color_current;
                    });
                },
                0 },
            { "vector-effect", false, &copy_svg_geometry<&SvgGeometry::vector_effect>, 0 },
            { "animation", false, [](S& to, S const& from) { to.animation = from.animation; }, 0 },
            { "animation-name", false, &copy_animation_list<&AnimationLists::names>, 0 },
            { "animation-duration", false, &copy_animation_list<&AnimationLists::durations>, 0 },
            { "animation-timing-function", false, &copy_animation_list<&AnimationLists::timing_functions>, 0 },
            { "animation-delay", false, &copy_animation_list<&AnimationLists::delays>, 0 },
            { "animation-iteration-count", false, &copy_animation_list<&AnimationLists::iteration_counts>, 0 },
            { "animation-direction", false, &copy_animation_list<&AnimationLists::directions>, 0 },
            { "animation-fill-mode", false, &copy_animation_list<&AnimationLists::fill_modes>, 0 },
            { "animation-play-state", false, &copy_animation_list<&AnimationLists::paused>, 0 },
            { "animation-composition", false, &copy_animation_list<&AnimationLists::compositions>, 0 },
            { "transition", false, [](S& to, S const& from) { to.transition = from.transition; }, 0 },
            { "transition-property", false, &copy_transition_list<&TransitionLists::properties>, 0 },
            { "transition-duration", false, &copy_transition_list<&TransitionLists::durations>, 0 },
            { "transition-timing-function", false, &copy_transition_list<&TransitionLists::timing_functions>, 0 },
            { "transition-delay", false, &copy_transition_list<&TransitionLists::delays>, 0 },
            { "transition-behavior", false, &copy_transition_list<&TransitionLists::allow_discrete>, 0 },
            { "transform", false, &copy_transform_part<&Transforms::list>, 0 },
            { "-webkit-transform", false, &copy_transform_part<&Transforms::list>, 0 },
            { "translate", false, &copy_transform_part<&Transforms::translate>, 0 },
            { "rotate", false, &copy_transform_part<&Transforms::rotate>, 0 },
            { "scale", false, &copy_transform_part<&Transforms::scale>, 0 },
            { "transform-origin", false,
                [](S& to, S const& from) {
                    Transforms const initial;
                    Transforms const& source = from.transforms ? *from.transforms : initial;
                    edit_transforms(to, [&](Transforms& t) {
                        t.origin_x = source.origin_x;
                        t.origin_y = source.origin_y;
                        t.origin_z = source.origin_z;
                        t.origin_set = source.origin_set;
                    });
                },
                0 },
            { "perspective-origin", false,
                [](S& to, S const& from) {
                    Transforms const initial;
                    Transforms const& source = from.transforms ? *from.transforms : initial;
                    edit_transforms(to, [&](Transforms& t) {
                        t.perspective_origin_x = source.perspective_origin_x;
                        t.perspective_origin_y = source.perspective_origin_y;
                    });
                },
                0 },
            { "transform-box", false, &copy_transform_part<&Transforms::box>, 0 },
            { "transform-style", false, &copy_transform_part<&Transforms::preserve_3d>, 0 },
            { "backface-visibility", false, &copy_transform_part<&Transforms::backface_hidden>, 0 },
            { "flex-direction", false, [](S& to, S const& from) { to.flex_direction = from.flex_direction; }, 0 },
            { "column-count", false, [](S& to, S const& from) { to.column_count = from.column_count; }, 0 },
            { "column-width", false, [](S& to, S const& from) { to.column_width = from.column_width; }, 0 },
            { "columns", false,
                [](S& to, S const& from) {
                    to.column_count = from.column_count;
                    to.column_width = from.column_width;
                },
                0 },
            { "column-rule-width", false, [](S& to, S const& from) { to.column_rule.width = from.column_rule.width; }, 0 },
            { "column-rule-style", false, [](S& to, S const& from) { to.column_rule.style = from.column_rule.style; }, 0 },
            { "column-rule-color", false,
                [](S& to, S const& from) {
                    to.column_rule.color = from.column_rule.color;
                    to.column_rule.current_color = from.column_rule.current_color;
                },
                0 },
            { "column-rule", false, [](S& to, S const& from) { to.column_rule = from.column_rule; }, 0 },
            { "column-span", false, [](S& to, S const& from) { to.column_span_all = from.column_span_all; }, 0 },
            { "column-fill", false, [](S& to, S const& from) { to.column_fill = from.column_fill; }, 0 },
            { "break-before", false, [](S& to, S const& from) { to.break_before = from.break_before; }, 0 },
            { "break-after", false, [](S& to, S const& from) { to.break_after = from.break_after; }, 0 },
            { "break-inside", false, [](S& to, S const& from) { to.break_inside = from.break_inside; }, 0 },
            { "page-break-before", false, [](S& to, S const& from) { to.break_before = from.break_before; }, 0 },
            { "page-break-after", false, [](S& to, S const& from) { to.break_after = from.break_after; }, 0 },
            { "page-break-inside", false, [](S& to, S const& from) { to.break_inside = from.break_inside; }, 0 },
            { "orphans", true, [](S& to, S const& from) { to.orphans = from.orphans; }, 0 },
            { "widows", true, [](S& to, S const& from) { to.widows = from.widows; }, 0 },
            // (The scheme used for it was settled before the colors, by cascade_declared.)
            { "color-scheme", true, [](S& to, S const& from) { to.color_scheme = from.color_scheme; }, 0 },
            { "box-decoration-break", false, [](S& to, S const& from) { to.box_decoration_clone = from.box_decoration_clone; }, 0 },
            { "-webkit-box-orient", false, [](S& to, S const& from) { to.webkit_box_vertical = from.webkit_box_vertical; }, 0 },
            { "flex-wrap", false, [](S& to, S const& from) { to.flex_wrap = from.flex_wrap; }, 0 },
            { "flex-flow", false,
                [](S& to, S const& from) {
                    to.flex_direction = from.flex_direction;
                    to.flex_wrap = from.flex_wrap;
                },
                0 },
            { "justify-content", false, [](S& to, S const& from) { copy_alignment(to, from, AlignmentProperty::JustifyContent); }, 0 },
            { "align-items", false, [](S& to, S const& from) { copy_alignment(to, from, AlignmentProperty::AlignItems); }, 0 },
            { "align-self", false, [](S& to, S const& from) { copy_alignment(to, from, AlignmentProperty::AlignSelf); }, 0 },
            { "align-content", false, [](S& to, S const& from) { copy_alignment(to, from, AlignmentProperty::AlignContent); }, 0 },
            { "flex-grow", false, [](S& to, S const& from) { to.flex_grow = from.flex_grow; }, 0 },
            { "flex-shrink", false, [](S& to, S const& from) { to.flex_shrink = from.flex_shrink; }, 0 },
            { "flex-basis", false, [](S& to, S const& from) { to.flex_basis = from.flex_basis; }, 0 },
            { "flex", false,
                [](S& to, S const& from) {
                    to.flex_grow = from.flex_grow;
                    to.flex_shrink = from.flex_shrink;
                    to.flex_basis = from.flex_basis;
                },
                0 },
            { "row-gap", false,
                [](S& to, S const& from) {
                    to.row_gap = from.row_gap;
                    to.row_gap_normal = from.row_gap_normal;
                },
                0 },
            { "column-gap", false,
                [](S& to, S const& from) {
                    to.column_gap = from.column_gap;
                    to.column_gap_normal = from.column_gap_normal;
                },
                0 },
            { "gap", false,
                [](S& to, S const& from) {
                    to.row_gap = from.row_gap;
                    to.row_gap_normal = from.row_gap_normal;
                    to.column_gap = from.column_gap;
                    to.column_gap_normal = from.column_gap_normal;
                },
                0 },
            { "order", false, [](S& to, S const& from) { to.order = from.order; }, 0 },
            { "border-collapse", true, [](S& to, S const& from) { to.border_collapse = from.border_collapse; }, 0 },
            { "border-spacing", true,
                [](S& to, S const& from) {
                    to.border_spacing_horizontal = from.border_spacing_horizontal;
                    to.border_spacing_vertical = from.border_spacing_vertical;
                },
                0 },
            { "caption-side", true, [](S& to, S const& from) { to.caption_side = from.caption_side; }, 0 },
            { "empty-cells", true, [](S& to, S const& from) { to.empty_cells = from.empty_cells; }, 0 },
            { "table-layout", false, [](S& to, S const& from) { to.table_layout = from.table_layout; }, 0 },
            { "justify-items", false, [](S& to, S const& from) { copy_alignment(to, from, AlignmentProperty::JustifyItems); }, 0 },
            { "justify-self", false, [](S& to, S const& from) { copy_alignment(to, from, AlignmentProperty::JustifySelf); }, 0 },
            { "place-items", false, [](S& to, S const& from) { copy_alignment(to, from, AlignmentProperty::AlignItems); copy_alignment(to, from, AlignmentProperty::JustifyItems); }, 0 },
            { "place-self", false, [](S& to, S const& from) { copy_alignment(to, from, AlignmentProperty::AlignSelf); copy_alignment(to, from, AlignmentProperty::JustifySelf); }, 0 },
            { "place-content", false, [](S& to, S const& from) { copy_alignment(to, from, AlignmentProperty::AlignContent); copy_alignment(to, from, AlignmentProperty::JustifyContent); }, 0 },
            { "grid-template-columns", false,
                [](S& to, S const& from) { to.grid_template_columns = from.grid_template_columns; }, 0 },
            { "grid-template-rows", false,
                [](S& to, S const& from) { to.grid_template_rows = from.grid_template_rows; }, 0 },
            { "grid-template-areas", false,
                [](S& to, S const& from) { to.grid_template_areas = from.grid_template_areas; }, 0 },
            { "grid-template", false,
                [](S& to, S const& from) {
                    to.grid_template_columns = from.grid_template_columns;
                    to.grid_template_rows = from.grid_template_rows;
                    to.grid_template_areas = from.grid_template_areas;
                },
                0 },
            { "grid-auto-columns", false,
                [](S& to, S const& from) { to.grid_auto_columns = from.grid_auto_columns; }, 0 },
            { "grid-auto-rows", false, [](S& to, S const& from) { to.grid_auto_rows = from.grid_auto_rows; }, 0 },
            { "grid-auto-flow", false, [](S& to, S const& from) { to.grid_auto_flow = from.grid_auto_flow; }, 0 },
            { "grid-lanes-direction", false,
                [](S& to, S const& from) { to.grid_lanes_direction = from.grid_lanes_direction; }, 0 },
            { "grid-lanes-pack", false, [](S& to, S const& from) { to.grid_lanes_dense = from.grid_lanes_dense; }, 0 },
            { "flow-tolerance", false, [](S& to, S const& from) { to.flow_tolerance = from.flow_tolerance; }, 0 },
            { "fit-tolerance", false, [](S& to, S const& from) { to.flow_tolerance = from.flow_tolerance; }, 0 },
            { "grid-lanes", false,
                [](S& to, S const& from) {
                    to.grid_template_columns = from.grid_template_columns;
                    to.grid_template_rows = from.grid_template_rows;
                    to.grid_template_areas = from.grid_template_areas;
                    to.grid_lanes_direction = from.grid_lanes_direction;
                },
                0 },
            { "grid", false,
                [](S& to, S const& from) {
                    to.grid_template_columns = from.grid_template_columns;
                    to.grid_template_rows = from.grid_template_rows;
                    to.grid_template_areas = from.grid_template_areas;
                    to.grid_auto_columns = from.grid_auto_columns;
                    to.grid_auto_rows = from.grid_auto_rows;
                    to.grid_auto_flow = from.grid_auto_flow;
                },
                0 },
            { "grid-row-start", false, [](S& to, S const& from) { to.grid_row_start = from.grid_row_start; }, 0 },
            { "grid-row-end", false, [](S& to, S const& from) { to.grid_row_end = from.grid_row_end; }, 0 },
            { "grid-column-start", false,
                [](S& to, S const& from) { to.grid_column_start = from.grid_column_start; }, 0 },
            { "grid-column-end", false, [](S& to, S const& from) { to.grid_column_end = from.grid_column_end; }, 0 },
            { "grid-row", false,
                [](S& to, S const& from) {
                    to.grid_row_start = from.grid_row_start;
                    to.grid_row_end = from.grid_row_end;
                },
                0 },
            { "grid-column", false,
                [](S& to, S const& from) {
                    to.grid_column_start = from.grid_column_start;
                    to.grid_column_end = from.grid_column_end;
                },
                0 },
            { "grid-area", false,
                [](S& to, S const& from) {
                    to.grid_row_start = from.grid_row_start;
                    to.grid_row_end = from.grid_row_end;
                    to.grid_column_start = from.grid_column_start;
                    to.grid_column_end = from.grid_column_end;
                },
                0 },
            { "color", true, [](S& to, S const& from) { to.color = from.color; }, 0 },
            { "background-color", false,
                [](S& to, S const& from) {
                    to.background_color = from.background_color;
                    to.background_color_current = from.background_color_current;
                },
                0 },
            { "background-image", false, [](S& to, S const& from) { to.background_images = from.background_images; }, 0 },
            { "background-repeat", false, [](S& to, S const& from) { to.background_repeats = from.background_repeats; }, 0 },
            { "background-position", false,
                [](S& to, S const& from) { to.background_positions = from.background_positions; }, 0 },
            { "background-attachment", false, [](S& to, S const& from) { to.background_attachments = from.background_attachments; }, 0 },
            { "background-size", false, [](S& to, S const& from) { to.background_sizes = from.background_sizes; }, 0 },
            { "background-origin", false, [](S& to, S const& from) { to.background_origins = from.background_origins; }, 0 },
            { "background-clip", false, [](S& to, S const& from) { to.background_clips = from.background_clips; }, 0 },
            { "background", false,
                [](S& to, S const& from) {
                    to.background_color = from.background_color;
                    to.background_images = from.background_images;
                    to.background_repeats = from.background_repeats;
                    to.background_positions = from.background_positions;
                    to.background_sizes = from.background_sizes;
                    to.background_origins = from.background_origins;
                    to.background_clips = from.background_clips;
                    to.background_blends = from.background_blends;
                    to.background_attachments = from.background_attachments;
                },
                0 },
            { "font-size", true, [](S& to, S const& from) { to.font_size = from.font_size; }, 0 },
            { "font-weight", true, [](S& to, S const& from) { to.font_weight = from.font_weight; }, 0 },
            { "font-stretch", true, [](S& to, S const& from) { to.font_stretch = from.font_stretch; }, 0 },
            { "font-style", true, [](S& to, S const& from) { to.font_style = from.font_style; }, 0 },
            { "font-family", true, [](S& to, S const& from) { to.font_family = from.font_family; }, 0 },
            { "line-height", true, [](S& to, S const& from) { to.line_height = from.line_height; }, 0 },
            { "font", true,
                [](S& to, S const& from) {
                    to.font_size = from.font_size;
                    to.font_weight = from.font_weight;
                    to.font_style = from.font_style;
                    to.font_family = from.font_family;
                    to.line_height = from.line_height;
                    to.font_stretch = from.font_stretch;
                    to.font_variant = from.font_variant;
                    to.font_feature_settings = from.font_feature_settings;
                    to.font_variation_settings = from.font_variation_settings;
                    to.font_kerning = from.font_kerning;
                    to.font_language_override = from.font_language_override;
                },
                0 },
            { "vertical-align", false, [](S& to, S const& from) { to.vertical_align = from.vertical_align; }, 0 },
            { "alignment-baseline", false, [](S& to, S const& from) { to.vertical_align.alignment = from.vertical_align.alignment; }, 0 },
            { "baseline-shift", false,
                [](S& to, S const& from) {
                    to.vertical_align.shift = from.vertical_align.shift;
                    to.vertical_align.offset = from.vertical_align.offset;
                },
                0 },
            { "baseline-source", false, [](S& to, S const& from) { to.vertical_align.source = from.vertical_align.source; }, 0 },
            { "dominant-baseline", true, [](S& to, S const& from) { to.dominant_baseline = from.dominant_baseline; }, 0 },
            { "initial-letter", false, [](S& to, S const& from) { to.initial_letter = from.initial_letter; }, 0 },
            // text-align is a shorthand of text-align-all and
            // text-align-last (css-text-3 §7.1), so it carries both.
            { "text-align", true,
                [](S& to, S const& from) {
                    to.text_align = from.text_align;
                    to.text_align_blocks = from.text_align_blocks;
                    to.text_align_last = from.text_align_last;
                },
                0 },
            { "text-align-last", true,
                [](S& to, S const& from) { to.text_align_last = from.text_align_last; }, 0 },
            { "text-justify", true, [](S& to, S const& from) { to.text_justify = from.text_justify; }, 0 },
            { "direction", true, [](S& to, S const& from) { to.direction = from.direction; }, 0 },
            { "writing-mode", true, [](S& to, S const& from) { to.writing_mode = from.writing_mode; }, 0 },
            { "text-orientation", true,
                [](S& to, S const& from) { to.text_orientation = from.text_orientation; }, 0 },
            { "unicode-bidi", false, [](S& to, S const& from) { to.unicode_bidi = from.unicode_bidi; }, 0 },
            { "letter-spacing", true, [](S& to, S const& from) { to.letter_spacing = from.letter_spacing; }, 0 },
            { "word-spacing", true, [](S& to, S const& from) { to.word_spacing = from.word_spacing; }, 0 },
            { "text-indent", true, [](S& to, S const& from) { to.text_indent = from.text_indent; }, 0 },
            { "white-space", true, [](S& to, S const& from) { to.white_space = from.white_space; }, 0 },
            { "text-wrap", true,
                [](S& to, S const& from) {
                    to.white_space = with_wrap(to.white_space, wraps(from.white_space));
                    to.text_wrap_style = from.text_wrap_style;
                },
                0 },
            { "text-wrap-mode", true,
                [](S& to, S const& from) { to.white_space = with_wrap(to.white_space, wraps(from.white_space)); }, 0 },
            { "text-wrap-style", true, [](S& to, S const& from) { to.text_wrap_style = from.text_wrap_style; }, 0 },
            { "text-box-trim", false, [](S& to, S const& from) { to.text_box_trim = from.text_box_trim; }, 0 },
            { "text-box-edge", true, [](S& to, S const& from) { to.text_box_edge = from.text_box_edge; }, 0 },
            { "line-fit-edge", true, [](S& to, S const& from) { to.line_fit_edge = from.line_fit_edge; }, 0 },
            { "text-box", false,
                [](S& to, S const& from) {
                    to.text_box_trim = from.text_box_trim;
                    to.text_box_edge = from.text_box_edge;
                },
                0 },
            { "border-image", false, [](S& to, S const& from) { to.border_image = from.border_image; }, 0 },
            { "border-image-source", false, [](S& to, S const& from) { copy_border_image(to, from, [](BorderImage& a, BorderImage const& b) { a.source = b.source; }); }, 0 },
            { "border-image-slice", false, [](S& to, S const& from) { copy_border_image(to, from, [](BorderImage& a, BorderImage const& b) { a.slice = b.slice; a.fill = b.fill; }); }, 0 },
            { "border-image-width", false, [](S& to, S const& from) { copy_border_image(to, from, [](BorderImage& a, BorderImage const& b) { a.width = b.width; }); }, 0 },
            { "border-image-outset", false, [](S& to, S const& from) { copy_border_image(to, from, [](BorderImage& a, BorderImage const& b) { a.outset = b.outset; }); }, 0 },
            { "border-image-repeat", false, [](S& to, S const& from) { copy_border_image(to, from, [](BorderImage& a, BorderImage const& b) { a.repeat_x = b.repeat_x; a.repeat_y = b.repeat_y; }); }, 0 },
            { "word-break", true, [](S& to, S const& from) { to.word_break = from.word_break; }, 0 },
            { "hyphens", true, [](S& to, S const& from) { to.hyphens = from.hyphens; }, 0 },
            { "hyphenate-character", true,
                [](S& to, S const& from) { to.hyphenate_character = from.hyphenate_character; }, 0 },
            { "line-break", true, [](S& to, S const& from) { to.line_break = from.line_break; }, 0 },
            { "overflow-wrap", true, [](S& to, S const& from) { to.overflow_wrap = from.overflow_wrap; }, 0 },
            { "font-kerning", true, [](S& to, S const& from) { to.font_kerning = from.font_kerning; }, 0 },
            { "font-synthesis-weight", true,
                [](S& to, S const& from) { to.font_synthesis_weight = from.font_synthesis_weight; }, 0 },
            { "font-synthesis-style", true,
                [](S& to, S const& from) { to.font_synthesis_style = from.font_synthesis_style; }, 0 },
            { "font-synthesis-small-caps", true,
                [](S& to, S const& from) { to.font_synthesis_small_caps = from.font_synthesis_small_caps; }, 0 },
            { "font-synthesis-position", true,
                [](S& to, S const& from) { to.font_synthesis_position = from.font_synthesis_position; }, 0 },
            { "font-synthesis", true,
                [](S& to, S const& from) {
                    to.font_synthesis_weight = from.font_synthesis_weight;
                    to.font_synthesis_style = from.font_synthesis_style;
                    to.font_synthesis_small_caps = from.font_synthesis_small_caps;
                    to.font_synthesis_position = from.font_synthesis_position;
                },
                0 },
            { "font-feature-settings", true,
                [](S& to, S const& from) { to.font_feature_settings = from.font_feature_settings; }, 0 },
            { "font-variation-settings", true,
                [](S& to, S const& from) { to.font_variation_settings = from.font_variation_settings; }, 0 },
            { "font-variant", true, [](S& to, S const& from) { to.font_variant = from.font_variant; }, 0 },
            { "font-language-override", true,
                [](S& to, S const& from) { to.font_language_override = from.font_language_override; }, 0 },
            { "font-variant-ligatures", true,
                [](S& to, S const& from) { to.font_variant.ligatures = from.font_variant.ligatures; }, 0 },
            { "font-variant-caps", true, [](S& to, S const& from) { to.font_variant.caps = from.font_variant.caps; }, 0 },
            { "font-variant-numeric", true,
                [](S& to, S const& from) { to.font_variant.numeric = from.font_variant.numeric; }, 0 },
            { "font-variant-east-asian", true,
                [](S& to, S const& from) { to.font_variant.east_asian = from.font_variant.east_asian; }, 0 },
            { "font-variant-position", true,
                [](S& to, S const& from) { to.font_variant.position = from.font_variant.position; }, 0 },
            { "font-variant-alternates", true,
                [](S& to, S const& from) {
                    to.font_variant.alternates = from.font_variant.alternates;
                    to.font_variant.historical_forms = from.font_variant.historical_forms;
                },
                0 },
            { "text-transform", true,
                [](S& to, S const& from) { to.text_transform = from.text_transform; }, 0 },
            { "list-style-type", true, [](S& to, S const& from) { to.list_style_type = from.list_style_type; }, 0 },
            { "list-style-position", true,
                [](S& to, S const& from) { to.list_style_position = from.list_style_position; }, 0 },
            { "list-style", true,
                [](S& to, S const& from) {
                    to.list_style_type = from.list_style_type;
                    to.list_style_position = from.list_style_position;
                    to.list_style_image = from.list_style_image;
                },
                0 },
            { "list-style-image", true, [](S& to, S const& from) { to.list_style_image = from.list_style_image; }, 0 },
            { "text-decoration", false,
                [](S& to, S const& from) {
                    to.text_decoration_line = from.text_decoration_line;
                    to.text_decoration_style = from.text_decoration_style;
                    to.text_decoration_color = from.text_decoration_color;
                    to.text_decoration_current_color = from.text_decoration_current_color;
                    to.text_decoration_thickness = from.text_decoration_thickness;
                },
                0 },
            { "text-decoration-line", false,
                [](S& to, S const& from) { to.text_decoration_line = from.text_decoration_line; }, 0 },
            { "text-decoration-style", false,
                [](S& to, S const& from) { to.text_decoration_style = from.text_decoration_style; }, 0 },
            { "text-decoration-color", false,
                [](S& to, S const& from) {
                    to.text_decoration_color = from.text_decoration_color;
                    to.text_decoration_current_color = from.text_decoration_current_color;
                },
                0 },
            { "text-decoration-thickness", false,
                [](S& to, S const& from) { to.text_decoration_thickness = from.text_decoration_thickness; }, 0 },
            { "text-underline-offset", true,
                [](S& to, S const& from) { to.text_underline_offset = from.text_underline_offset; }, 0 },
            { "text-underline-position", true,
                [](S& to, S const& from) { to.text_underline_position = from.text_underline_position; }, 0 },
            { "text-decoration-skip-ink", true,
                [](S& to, S const& from) { to.text_decoration_skip_ink = from.text_decoration_skip_ink; }, 0 },
            { "content", false, [](S& to, S const& from) { to.content = from.content; }, 0 },
            { "quotes", true, [](S& to, S const& from) { to.quotes = from.quotes; }, 0 },
            { "counter-reset", false, [](S& to, S const& from) { to.counter_reset = from.counter_reset; }, 0 },
            { "counter-increment", false,
                [](S& to, S const& from) { to.counter_increment = from.counter_increment; }, 0 },
            { "counter-set", false, [](S& to, S const& from) { to.counter_set = from.counter_set; }, 0 },
        });
        return table;
    }

    // Applies a CSS-wide keyword to one property, or with `all` to every
    // property the table knows (custom properties aside, which cascade on
    // their own).
    static void apply_wide(ComputedStyle& style, ComputedStyle const& parent, std::string_view name,
        Wide wide, bool& border_top_color_set, bool& border_right_color_set,
        bool& border_bottom_color_set, bool& border_left_color_set)
    {
        // The initial values; a border's width is medium, as the cascade starts it.
        static ComputedStyle const initial = [] {
            ComputedStyle values;
            for (BorderSide* side : { &values.border_top, &values.border_right, &values.border_bottom, &values.border_left })
                side->width = 3;
            return values;
        }();
        // The size was settled in the font-size pass, in cascade order with
        // every other font-size declaration; a copy here would undo a later
        // one.
        float const settled_font_size = style.font_size;
        auto const apply_one = [&](PropertyCopy const& property) {
            bool const from_parent = wide == Wide::Inherit || (wide == Wide::Unset && property.inherited);
            ComputedStyle const& from = from_parent ? parent : initial;
            property.copy(style, from);
            style.font_size = settled_font_size;
            // The initial color is CanvasText (css-color-4 §3), which on an
            // element whose used color scheme is dark is white.
            if (!from_parent && property.name == "color" && dark_colors())
                style.color = Color::rgb(255, 255, 255);
            if (from_parent && !property.inherited)
                style.inherits_explicitly = true;
            // justify-items starts as `legacy`, which is the parent's value
            // where that carries the word (css-align-3 §6.3).
            if (!from_parent && (property.name == "justify-items" || property.name == "place-items")
                && parent.justify_items_word.legacy)
                copy_alignment(style, parent, AlignmentProperty::JustifyItems);
            // A parent's border color that was currentColor inherits as the
            // keyword: this element's own color, settled at the end.
            if (property.border_colors & 1)
                border_top_color_set = from_parent && !from.border_top.current_color;
            if (property.border_colors & 2)
                border_right_color_set = from_parent && !from.border_right.current_color;
            if (property.border_colors & 4)
                border_bottom_color_set = from_parent && !from.border_bottom.current_color;
            if (property.border_colors & 8)
                border_left_color_set = from_parent && !from.border_left.current_color;
        };
        if (name == "all") {
            for (PropertyCopy const& property : property_copies()) {
                // Longhands only: a shorthand's members are covered by them.
                if (property.name == "margin" || property.name == "padding" || property.name == "border"
                    || property.name == "border-top" || property.name == "border-right"
                    || property.name == "border-bottom" || property.name == "border-left"
                    || property.name == "border-width" || property.name == "border-style"
                    || property.name == "border-color" || property.name == "border-radius"
                    || property.name == "inset"
                    || property.name == "flex-flow" || property.name == "flex" || property.name == "gap"
                    || property.name == "container" || property.name == "contain-intrinsic-size"
                    || property.name == "place-items"
                    || property.name == "place-self" || property.name == "place-content"
                    || property.name == "grid-template" || property.name == "grid"
                    || property.name == "grid-lanes" || property.name == "fit-tolerance"
                    || property.name == "grid-row" || property.name == "grid-column"
                    || property.name == "grid-area"
                    || property.name == "columns" || property.name == "column-rule"
                    || property.name == "page-break-before" || property.name == "page-break-after"
                    || property.name == "page-break-inside"
                    || property.name == "background" || property.name == "font"
                    || property.name == "list-style" || property.name == "-webkit-transform"
                    || property.name == "animation" || property.name == "transition"
                    || property.name == "overflow-x" || property.name == "overflow-y"
                    || property.name == "text-decoration" || property.name == "text-emphasis")
                    continue;
                // css-cascade-5 §3.2: `all` is every property but these two.
                if (property.name == "direction" || property.name == "unicode-bidi")
                    continue;
                apply_one(property);
            }
            return;
        }
        for (PropertyCopy const& property : property_copies()) {
            if (property.name == name) {
                apply_one(property);
                return;
            }
        }
    }

    // --- Custom properties and var() ------------------------------------------

    static bool is_var(ComponentValue const& value)
    {
        return value.is_function() && ascii_ci_equals(value.function().name, "var");
    }

    static bool contains_var(std::vector<ComponentValue> const& values)
    {
        for (ComponentValue const& value : values) {
            if (value.is_function()) {
                if (is_var(value) || contains_var(value.function().values))
                    return true;
            } else if (value.is_block() && contains_var(value.block().values)) {
                return true;
            }
        }
        return false;
    }

    static std::vector<ComponentValue> trimmed(std::vector<ComponentValue> const& values)
    {
        std::size_t start = 0;
        std::size_t end = values.size();
        while (start < end && values[start].is_token(Token::Type::Whitespace))
            ++start;
        while (end > start && values[end - 1].is_token(Token::Type::Whitespace))
            --end;
        return std::vector<ComponentValue>(values.begin() + static_cast<std::ptrdiff_t>(start),
            values.begin() + static_cast<std::ptrdiff_t>(end));
    }

    // Replaces every var() in `in` with the named custom property's value,
    // or the fallback after the comma, into `out`. False when a reference
    // has neither (the declaration is then invalid at computed-value
    // time), when the nesting runs too deep, or when the result outgrows
    // the budget — the guard against a value that doubles itself. `lookup`
    // answers a name with the value it stands for, or null for none.
    template<typename Lookup>
    static bool substitute_vars(std::span<ComponentValue const> in, Lookup const& lookup,
        std::vector<ComponentValue>& out, int depth, std::size_t& budget)
    {
        if (depth > 32)
            return false;
        for (ComponentValue const& value : in) {
            if (budget == 0)
                return false;
            --budget;
            if (value.is_function()) {
                FunctionValue const& function = value.function();
                if (is_var(value)) {
                    std::vector<ComponentValue> const& arguments = function.values;
                    std::size_t i = 0;
                    while (i < arguments.size() && arguments[i].is_token(Token::Type::Whitespace))
                        ++i;
                    if (i >= arguments.size() || !arguments[i].is_token(Token::Type::Ident)
                        || !arguments[i].token().value.starts_with("--"))
                        return false;
                    std::string const& name = arguments[i].token().value;
                    ++i;
                    while (i < arguments.size() && arguments[i].is_token(Token::Type::Whitespace))
                        ++i;
                    bool has_fallback = false;
                    std::span<ComponentValue const> fallback;
                    if (i < arguments.size()) {
                        if (!arguments[i].is_token(Token::Type::Comma))
                            return false;
                        has_fallback = true;
                        fallback = std::span<ComponentValue const>(arguments).subspan(i + 1);
                    }
                    if (std::vector<ComponentValue> const* found = lookup(name)) {
                        if (found->size() > budget)
                            return false;
                        budget -= found->size();
                        out.insert(out.end(), found->begin(), found->end());
                    } else if (has_fallback) {
                        if (!substitute_vars(fallback, lookup, out, depth + 1, budget))
                            return false;
                    } else {
                        return false;
                    }
                    continue;
                }
                FunctionValue copy;
                copy.name = function.name;
                if (!substitute_vars(function.values, lookup, copy.values, depth + 1, budget))
                    return false;
                out.push_back(ComponentValue { std::move(copy) });
            } else if (value.is_block()) {
                SimpleBlock copy;
                copy.open = value.block().open;
                if (!substitute_vars(value.block().values, lookup, copy.values, depth + 1, budget))
                    return false;
                out.push_back(ComponentValue { std::move(copy) });
            } else {
                out.push_back(value);
            }
        }
        return true;
    }

    // A custom property one element declares, as its cascade leaves it: the
    // latest declaration of the name, its raw value trimmed, `initial` (the
    // guaranteed-invalid value) or `inherit` and `unset`, which for a custom
    // property both keep the inherited value.
    struct DeclaredCustom {
        std::string const* name = nullptr;
        std::vector<ComponentValue> value;
        bool valid = true;
        bool keeps_inherited = false;
        // What it settled to for another element, to be shared (`value` is
        // then empty); and the sheet's declaration it is, when what it
        // settles to here may be kept for the next.
        CustomProperties::Entry ready = nullptr;
        Declaration const* kept_by = nullptr;
    };

    // Where `name` is in `own`, sorted by name; own.size() when it is not.
    static std::size_t declared_index(std::vector<DeclaredCustom> const& own, std::string_view name)
    {
        auto const it = std::lower_bound(own.begin(), own.end(), name,
            [](DeclaredCustom const& declared, std::string_view key) { return std::string_view(*declared.name) < key; });
        if (it != own.end() && *it->name == name)
            return static_cast<std::size_t>(it - own.begin());
        return own.size();
    }

    // The names every var() in `values` refers to, those in fallbacks too.
    static void collect_var_names(std::span<ComponentValue const> values, std::vector<std::string_view>& names)
    {
        for (ComponentValue const& value : values) {
            if (value.is_function()) {
                if (is_var(value)) {
                    for (ComponentValue const& argument : value.function().values) {
                        if (argument.is_token(Token::Type::Ident) && argument.token().value.starts_with("--")) {
                            names.push_back(argument.token().value);
                            break;
                        }
                    }
                }
                collect_var_names(value.function().values, names);
            } else if (value.is_block()) {
                collect_var_names(value.block().values, names);
            }
        }
    }

    // An entry a new set takes over from an older one: the same object,
    // never a copy of its name or its tokens.
    static CustomProperties::Entry carry(CustomProperties::Entry const& entry) { return entry; }

    // The registrations in force for a document: its @property rules under
    // its scripts' own; null for none. Kept while neither changes.
    std::shared_ptr<Registrations const> registry;
    dom::Document const* registry_document = nullptr;
    std::uint64_t registry_version = 0;
    Registrations const* registrations_for(dom::Document const& document)
    {
        Registrations const* const scripts = script_registrations(document);
        if (!scripts) {
            set_registrations_in_force(set.property_rules);
            return set.property_rules.get();
        }
        std::uint64_t const version = script_registrations_version(document);
        if (!registry || registry_document != &document || registry_version != version) {
            Registrations merged = set.property_rules ? *set.property_rules : Registrations {};
            for (auto const& [name, registration] : *scripts)
                merged.insert_or_assign(name, registration);
            registry = std::make_shared<Registrations const>(std::move(merged));
            registry_document = &document;
            registry_version = version;
        }
        set_registrations_in_force(registry);
        return registry.get();
    }

    // A registered custom property's value as the element has it (§2.4):
    // what it declared, computed to its syntax, else (invalid at
    // computed-value time, or not declared) what it inherits or its initial
    // value. The font is settled by now: a length in em is the element's.
    void settle_registered(ComputedStyle& style, ComputedStyle const& parent, Registrations const& registered,
        std::vector<std::pair<std::string const*, char>> const& said)
    {
        ValueReaders readers;
        LengthContext const context = length_context(style, own_ratios);
        readers.device_scale = context.device_scale;
        readers.length = [context](ComponentValue const& value, bool percent_too) { return parse_length_percent(value, context, false, percent_too); };
        readers.number = [](ComponentValue const& value) { return parse_number_value(value); };
        readers.percentage = [](ComponentValue const& value) { return parse_percentage_value(value); };
        Color const current = style.color;
        readers.color = [current](ComponentValue const& value) { return parse_color_component(value, current); };
        readers.angle = [](ComponentValue const& value) -> std::optional<double> {
            std::optional<float> const degrees = parse_angle(value);
            return degrees ? std::optional(static_cast<double>(*degrees)) : std::nullopt;
        };
        readers.time = [](ComponentValue const& value) { return parse_time(value); };
        std::vector<std::pair<std::string const*, std::optional<std::vector<ComponentValue>>>> changes;
        for (auto const& [name, registration] : registered) {
            char how = 0;
            for (auto const& [declared, word] : said) {
                if (*declared == name)
                    how = word;
            }
            std::vector<ComponentValue> const* const inherited = parent.custom ? parent.custom->find(name) : nullptr;
            std::vector<ComponentValue> const* const now = style.custom ? style.custom->find(name) : nullptr;
            std::optional<std::vector<ComponentValue>> const& initial = registration.initial;
            auto const from_parent = [&]() -> std::optional<std::vector<ComponentValue>> { return inherited ? std::optional(*inherited) : initial; };
            std::optional<std::vector<ComponentValue>> value;
            if (how == 'v') {
                if (now)
                    value = compute_registered(registration.syntax, *now, readers);
                if (!value)
                    value = registration.inherits ? from_parent() : initial;
            } else if (how == 'i') {
                value = initial;
            } else if (how == 'h' || registration.inherits) {
                value = from_parent();
            } else {
                value = initial;
            }
            bool const unchanged = value ? now && same_values(*now, *value) : !now;
            if (!unchanged)
                changes.emplace_back(&name, std::move(value));
        }
        if (changes.empty())
            return;
        auto made = std::make_shared<CustomProperties>();
        std::shared_ptr<CustomProperties const> const& custom = style.custom;
        if (custom) {
            made->base = custom->base ? custom->base : custom;
            if (custom->base)
                made->entries = custom->entries;
        }
        for (auto& [name, value] : changes) {
            auto const at = std::lower_bound(made->entries.begin(), made->entries.end(), *name,
                [](CustomProperties::Entry const& entry, std::string const& key) { return entry->name < key; });
            CustomProperties::Entry entry = std::make_shared<CustomProperty const>(*name, value ? std::move(*value) : std::vector<ComponentValue> {}, value.has_value());
            if (at != made->entries.end() && (*at)->name == *name)
                *at = std::move(entry);
            else
                made->entries.insert(at, std::move(entry));
        }
        if (!made->base) {
            std::erase_if(made->entries, [](CustomProperties::Entry const& entry) { return !entry->valid; });
            style.custom = made->entries.empty() ? nullptr : made;
            return;
        }
        style.custom = std::move(made);
    }

    // The custom properties an element declares (`own`, sorted by name, one
    // per name), over the inherited set: each declared value's var()
    // references resolved against the element's other declared values
    // first and the inherited set second, then stored substituted. The
    // references form a graph (css-variables-1 §2.3): every property on a
    // cycle holds the guaranteed-invalid value, as does one whose reference
    // has nothing to stand for it or which outgrows the budget, and a
    // property that refers to one of those takes its fallback. The graph is
    // walked as Tarjan's strongly connected components, which finish in an
    // order where everything a value refers to is settled before it is.
    //
    // The set it makes copies no token and no name: entries are shared
    // objects, the base set is shared outright, and only the entries that
    // already differed from the base in the parent are carried over, as
    // pointers, until they grow to rival the base and are folded into a new
    // flat one.
    static std::shared_ptr<CustomProperties const> settle_custom_properties(
        std::vector<DeclaredCustom>&& own, std::shared_ptr<CustomProperties const> const& inherited, SharedStyles* kept = nullptr)
    {
        std::size_t const count = own.size();
        auto const lookup = [&](std::string_view name) -> std::vector<ComponentValue> const* {
            std::size_t const index = declared_index(own, name);
            if (index < count)
                return !own[index].valid ? nullptr : own[index].ready ? &own[index].ready->value : &own[index].value;
            return inherited ? inherited->find(name) : nullptr;
        };
        // What a value with references settled to under the same inherited
        // set, when none of what it refers to is declared here.
        std::vector<bool> refers(count, false);
        for (std::size_t v = 0; kept && v < count; ++v) {
            if (!own[v].kept_by || own[v].ready || !own[v].valid || !contains_var(own[v].value))
                continue;
            refers[v] = true;
            std::vector<std::string_view> referenced;
            collect_var_names(own[v].value, referenced);
            bool const apart = std::none_of(referenced.begin(), referenced.end(), [&](std::string_view name) { return declared_index(own, name) < count; });
            if (!apart) {
                own[v].kept_by = nullptr;
                continue;
            }
            if (auto const found = kept->settled_with.find({ own[v].kept_by, inherited.get() }); found != kept->settled_with.end()) {
                own[v].ready = found->second.entry;
                own[v].valid = own[v].ready->valid;
                own[v].value.clear();
            }
        }

        std::size_t constexpr unvisited = std::numeric_limits<std::size_t>::max();
        std::vector<std::size_t> order(count, unvisited);
        std::vector<std::size_t> low(count, 0);
        std::vector<bool> on_stack(count, false);
        std::vector<std::size_t> stack;
        std::size_t next = 0;
        std::function<void(std::size_t)> const visit = [&](std::size_t const v) {
            order[v] = low[v] = next++;
            stack.push_back(v);
            on_stack[v] = true;
            bool refers_to_itself = false;
            std::vector<std::string_view> referenced;
            if (own[v].valid && contains_var(own[v].value))
                collect_var_names(own[v].value, referenced);
            for (std::string_view const name : referenced) {
                std::size_t const w = declared_index(own, name);
                if (w == count)
                    continue; // inherited, and so already settled
                if (w == v)
                    refers_to_itself = true;
                if (order[w] == unvisited) {
                    visit(w);
                    low[v] = std::min(low[v], low[w]);
                } else if (on_stack[w]) {
                    low[v] = std::min(low[v], order[w]);
                }
            }
            if (low[v] != order[v])
                return;
            // v is the first of a component: it and everything above it on
            // the stack, which is a cycle unless it is v alone.
            bool const cycle = stack.back() != v || refers_to_itself;
            for (;;) {
                std::size_t const w = stack.back();
                stack.pop_back();
                on_stack[w] = false;
                if (cycle)
                    own[w].valid = false;
                if (w == v)
                    break;
            }
            if (cycle || !own[v].valid || !contains_var(own[v].value))
                return;
            std::vector<ComponentValue> substituted;
            std::size_t budget = 65536;
            if (substitute_vars(own[v].value, lookup, substituted, 0, budget))
                own[v].value = std::move(substituted);
            else
                own[v].valid = false;
        };
        for (std::size_t v = 0; v < count; ++v) {
            if (order[v] == unvisited)
                visit(v);
        }

        std::vector<CustomProperties::Entry> declared;
        declared.reserve(count);
        for (std::size_t v = 0; v < count; ++v) {
            DeclaredCustom& entry = own[v];
            if (entry.ready) {
                declared.push_back(std::move(entry.ready));
                continue;
            }
            declared.push_back(std::make_shared<CustomProperty const>(*entry.name, std::move(entry.value), entry.valid));
            if (!kept || !entry.kept_by)
                continue;
            if (!refers[v]) {
                kept->settled_plain.emplace(entry.kept_by, declared.back());
            } else {
                // (Bounded: a page whose every element has a set of its own
                // starts over.)
                if (kept->settled_with.size() >= 65536)
                    kept->settled_with.clear();
                kept->settled_with.insert_or_assign(SharedStyles::SettledKey { entry.kept_by, inherited.get() }, SharedStyles::SettledWith { inherited, declared.back() });
            }
        }

        auto settled = std::make_shared<CustomProperties>();
        std::shared_ptr<CustomProperties const> const base
            = !inherited ? nullptr : inherited->base ? inherited->base : inherited;
        if (!base) {
            for (CustomProperties::Entry& entry : declared) {
                if (entry->valid)
                    settled->entries.push_back(std::move(entry));
            }
            return settled->entries.empty() ? nullptr : settled;
        }

        // The parent's differences from the base, the declared ones winning;
        // an invalid entry is kept only where it hides a value of the base.
        static std::vector<CustomProperties::Entry> const none;
        std::vector<CustomProperties::Entry> const& carried = inherited->base ? inherited->entries : none;
        std::vector<CustomProperties::Entry> merged;
        merged.reserve(carried.size() + declared.size());
        bool changed = false;
        std::size_t i = 0;
        for (CustomProperties::Entry& entry : declared) {
            while (i < carried.size() && carried[i]->name < entry->name)
                merged.push_back(carry(carried[i++]));
            if (i < carried.size() && carried[i]->name == entry->name) {
                ++i;
                changed = true;
            }
            if (entry->valid || base->find(entry->name)) {
                merged.push_back(std::move(entry));
                changed = true;
            }
        }
        while (i < carried.size())
            merged.push_back(carry(carried[i++]));
        if (!changed)
            return inherited;

        if (merged.size() <= 16 || merged.size() * 2 <= base->entries.size()) {
            settled->base = base;
            settled->entries = std::move(merged);
            return settled;
        }
        // The differences rival the base: one flat set, the base for the
        // element's descendants in turn.
        std::vector<CustomProperties::Entry> const& under = base->entries;
        settled->entries.reserve(under.size() + merged.size());
        std::size_t j = 0;
        for (CustomProperties::Entry& entry : merged) {
            while (j < under.size() && under[j]->name < entry->name)
                settled->entries.push_back(carry(under[j++]));
            if (j < under.size() && under[j]->name == entry->name)
                ++j;
            if (entry->valid)
                settled->entries.push_back(std::move(entry));
        }
        while (j < under.size())
            settled->entries.push_back(carry(under[j++]));
        return settled;
    }

    ComputedStyle compute_for(dom::Element const& element, ComputedStyle const& parent)
    {
        matching_rules(element);
        if (record_before && previous_styles && set.settling == RuleSet::Settling::No && (set.reads_containers || set.reads_anchors))
            keep_from_before(element);
        ComputedStyle style = cascade(0, element, parent, true);
        style.selector_features = selector_features(element);
        return style;
    }

    // The @position-try rule a fallback names: the name is tree-scoped
    // (css-scoping-1 §3.5), looked for in the tree whose sheet wrote it and
    // then in each tree around that one.
    std::vector<Declaration> const* position_try_named(std::string const& name, dom::Node const* tree) const
    {
        if (name.empty())
            return nullptr;
        while (tree && tree->is_shadow_root()) {
            auto const& root = static_cast<dom::ShadowRoot const&>(*tree);
            if (RuleSet const* const own = set.scope_rules(root)) {
                if (auto const found = own->position_tries.find(name); found != own->position_tries.end())
                    return &found->second;
            }
            tree = &root.host().root();
        }
        auto const found = set.position_tries.find(name);
        return found == set.position_tries.end() ? nullptr : &found->second;
    }

    // The styles of the @position-try rules a box's fallbacks name
    // (css-anchor-position-1 §4.3): its cascade with the rule's declarations
    // in it, as an origin above the author's normal ones.
    void give_position_tries(std::size_t target, dom::Element const& element, ComputedStyle& style, ComputedStyle const& parent,
        bool with_style_attribute)
    {
        AnchorStyle const& own = anchor_style_of(style);
        std::vector<std::shared_ptr<ComputedStyle const>> tries;
        bool any = false;
        for (AnchorStyle::Fallback const& fallback : own.fallbacks) {
            std::vector<Declaration> const* const rule = position_try_named(fallback.name, own.fallbacks_tree);
            tries.push_back(rule ? std::make_shared<ComputedStyle const>(cascade_with(target, element, parent, with_style_attribute, nullptr, false, rule))
                                 : nullptr);
            any = any || rule;
        }
        if (any)
            edit_anchor_style(style, [&](AnchorStyle& s) { s.tries = std::move(tries); });
    }

    // The words of a class attribute, as the tokenizer splits them.
    template<typename Use>
    static void for_each_class(std::string_view value, Use const& use)
    {
        std::size_t start = 0;
        while (start < value.size()) {
            while (start < value.size() && is_tokenizer_whitespace(static_cast<unsigned char>(value[start])))
                ++start;
            std::size_t end = start;
            while (end < value.size() && !is_tokenizer_whitespace(static_cast<unsigned char>(value[end])))
                ++end;
            if (end > start)
                use(value.substr(start, end - start));
            start = end;
        }
    }

    // The element's features the set's selectors test on other elements,
    // as written (an attribute with its value), sorted: two lists of one
    // element differ exactly when a change could have reached further.
    std::shared_ptr<std::vector<std::string> const> selector_features(dom::Element const& element) const
    {
        if (set.reach.empty() && set.has_reads.keys.empty())
            return nullptr;
        // The features other elements' selectors test, and those a :has()
        // argument tests (which may turn a :has() above it).
        auto const tested = [this](std::string const& key) { return set.reach.contains(key) || set.has_reads.keys.contains(key); };
        std::vector<std::string> found;
        for (dom::Attr const& attribute : element.attributes()) {
            std::string const name = attribute.qualified_name();
            std::string const lower = RuleSet::lowercased(name);
            if (lower == "class") {
                for_each_class(attribute.value, [&](std::string_view word) {
                    if (tested("." + RuleSet::lowercased(word)))
                        found.push_back("." + std::string(word));
                });
            } else if (lower == "id" && tested("#" + RuleSet::lowercased(attribute.value))) {
                found.push_back("#" + attribute.value);
            }
            if (tested("[" + lower))
                found.push_back("[" + name + "=" + attribute.value);
        }
        // The states other elements' selectors test it in.
        for (auto const& [key, kind] : RuleSet::element_states) {
            if (tested(std::string(key)) && element_in_state(kind, element))
                found.emplace_back(key);
        }
        if (found.empty())
            return nullptr;
        std::sort(found.begin(), found.end());
        found.erase(std::unique(found.begin(), found.end()), found.end());
        return std::make_shared<std::vector<std::string> const>(std::move(found));
    }

    // The style a box had before this resolution: the element's, or one of
    // its generated boxes'; null when it had none.
    ComputedStyle const* previous_style(dom::Element const& element, std::size_t target) const
    {
        if (!previous_styles)
            return nullptr;
        ComputedStyle const* own = nullptr;
        // Between the layouts of one exchange, the style from before it.
        auto const kept = set.settling != RuleSet::Settling::No ? set.before_exchange.find(&element) : set.before_exchange.end();
        if (kept != set.before_exchange.end())
            own = kept->second.get();
        else if (auto const found = previous_styles->find(&element); found != previous_styles->end())
            own = &found->second;
        if (!own || target == 0)
            return own;
        GeneratedContent const* const generated = own->generated.get();
        if (!generated)
            return nullptr;
        std::optional<GeneratedBox> const& box = target == 1 ? generated->before : target == 9 ? generated->backdrop : generated->after;
        return box ? &box->style : nullptr;
    }

    // Whether this is an update of the page's own styles, which keeps those
    // it replaces for the exchange with layout that follows.
    bool record_before = false;
    void keep_from_before(dom::Element const& element) const
    {
        if (set.before_exchange.contains(&element))
            return;
        auto const found = previous_styles->find(&element);
        set.before_exchange.emplace(&element, found == previous_styles->end() ? nullptr : std::make_shared<ComputedStyle const>(found->second));
    }

    // The @keyframes rule a name finds for an element: its own shadow tree's
    // first, then the document's (css-scoping-1 §3.5, tree-scoped names).
    std::shared_ptr<KeyframesRule const> keyframes_named(dom::Element const& element, std::string const& name) const
    {
        if (element.document().has_shadow_trees()) {
            if (dom::Node const& root = element.root(); root.is_shadow_root()) {
                if (RuleSet const* const own = set.scope_rules(static_cast<dom::ShadowRoot const&>(root))) {
                    if (std::shared_ptr<KeyframesRule const> found = own->find_keyframes(name))
                        return found;
                }
            }
        }
        return set.find_keyframes(name);
    }

    // A keyframe's value as its element computes it: the declaration over
    // the element's base style, its var() read from that style and its
    // font-relative lengths against that style's font (web-animations-1
    // §5.3.2, "computed keyframes").
    class KeyframeContext final : public KeyframeComputer {
    public:
        KeyframeContext(Resolver& resolver, ComputedStyle const& base, ComputedStyle const& parent, std::size_t target,
            dom::Element const& element)
            : m_resolver(resolver)
            , m_base(base)
            , m_parent(parent)
            , m_target(target)
            , m_element(element)
        {
        }
        ComputedStyle computed_with(Declaration const& declaration) override
        {
            // `revert` in a keyframe rolls back to the built-in sheet's
            // style for the box (css-cascade-5 §7.3.4: the author origin
            // has the animations in it), found the first time one asks.
            ComputedStyle const* rolled_back = nullptr;
            if (rollback_keyword(declaration.value) == Rollback::Origin) {
                if (!m_user_agent) {
                    KeptMembers const kept(m_resolver);
                    m_user_agent = m_resolver.cascade_with(m_target, m_element, m_parent, false, nullptr, true);
                }
                rolled_back = &*m_user_agent;
            }
            return m_resolver.compute_declaration(m_base, m_parent, declaration, rolled_back);
        }
        std::vector<std::string> physical_names(std::string const& name) override
        {
            if (std::optional<LogicalMap> const logical
                = logical_mapping(name, m_base.direction == Direction::Rtl, m_base.writing_mode))
                return logical->names;
            return { name };
        }

    private:
        Resolver& m_resolver;
        ComputedStyle const& m_base;
        ComputedStyle const& m_parent;
        std::size_t m_target;
        dom::Element const& m_element;
        std::optional<ComputedStyle> m_user_agent;
    };

    // What a cascade leaves in the resolver for the declarations applied
    // after it, put back when a second cascade has run in between.
    class KeptMembers {
    public:
        explicit KeptMembers(Resolver& resolver)
            : m_resolver(resolver)
            , m_inherited_weight(resolver.inherited_weight)
            , m_own_ratios(resolver.own_ratios)
            , m_parent_ratios(resolver.parent_ratios)
            , m_styled_line(resolver.styled_line)
            , m_outer_line(resolver.outer_line)
            , m_styled_line_font_size(resolver.styled_line_font_size)
            , m_outer_line_font_size(resolver.outer_line_font_size)
            , m_styling(resolver.styling)
            , m_styling_pseudo(resolver.styling_pseudo)
        {
        }
        ~KeptMembers()
        {
            m_resolver.inherited_weight = m_inherited_weight;
            m_resolver.own_ratios = m_own_ratios;
            m_resolver.parent_ratios = m_parent_ratios;
            m_resolver.styled_line = m_styled_line;
            m_resolver.outer_line = m_outer_line;
            m_resolver.styled_line_font_size = m_styled_line_font_size;
            m_resolver.outer_line_font_size = m_outer_line_font_size;
            m_resolver.styling = m_styling;
            m_resolver.styling_pseudo = m_styling_pseudo;
        }
        KeptMembers(KeptMembers const&) = delete;
        KeptMembers& operator=(KeptMembers const&) = delete;

    private:
        Resolver& m_resolver;
        int m_inherited_weight;
        FontRatios m_own_ratios;
        FontRatios m_parent_ratios;
        LineHeight m_styled_line;
        LineHeight m_outer_line;
        float m_styled_line_font_size;
        float m_outer_line_font_size;
        dom::Element const* m_styling;
        bool m_styling_pseudo;
    };

    // `rolled_back`: the style a `revert` copies from.
    ComputedStyle compute_declaration(ComputedStyle const& base, ComputedStyle const& parent, Declaration const& given,
        ComputedStyle const* rolled_back = nullptr)
    {
        inherited_weight = parent.font_weight;
        ComputedStyle style = base;
        Declaration declaration;
        declaration.name = given.name;
        if (contains_var(given.value)) {
            std::size_t budget = 65536;
            auto const lookup = [&](std::string_view name) -> std::vector<ComponentValue> const* {
                return base.custom ? base.custom->find(name) : nullptr;
            };
            if (!substitute_vars(given.value, lookup, declaration.value, 0, budget))
                return style;
        } else {
            declaration.value = given.value;
        }
        bool top = false, right = false, bottom = false, left = false;
        std::string const name = lowercase_name(declaration.name);
        // revert-layer in a keyframe rolls back to the layers under the
        // animation's: the base style itself (css-cascade-5, revert-layer).
        if (Rollback const kind = rollback_keyword(declaration.value); kind == Rollback::Layer || kind == Rollback::Rule)
            return style;
        if (rolled_back && rollback_keyword(declaration.value) == Rollback::Origin) {
            if (std::optional<LogicalMap> const logical
                = logical_mapping(name, style.direction == Direction::Rtl, style.writing_mode)) {
                for (std::string const& physical : logical->names)
                    apply_wide(style, *rolled_back, physical, Wide::Inherit, top, right, bottom, left);
            } else {
                apply_wide(style, *rolled_back, name, Wide::Inherit, top, right, bottom, left);
            }
            if (name == "font-size" || name == "font")
                style.font_size = rolled_back->font_size;
            return style;
        }
        if (std::optional<Wide> const wide = wide_keyword(significant(declaration.value))) {
            apply_wide(style, parent, name, *wide, top, right, bottom, left);
            if (name == "font-size" || name == "font")
                style.font_size = *wide == Wide::Initial ? initial_font_size : parent.font_size;
            return style;
        }
        if (name == "font-size") {
            apply_font_size(style, parent, declaration);
            return style;
        }
        apply(style, declaration, nullptr, top, right, bottom, left);
        return style;
    }

    // Writes an animation's value for one property into a style being
    // cascaded: the typed value, or the computed value copied whole.
    void write_animated_property(ComputedStyle& style, AnimatedProperty const& animated, bool& top, bool& right,
        bool& bottom, bool& left)
    {
        if (animated.value && animated.property) {
            unsigned sides = 0;
            write_animated(*animated.property, *animated.value, style, sides);
            top = top || (sides & 1);
            right = right || (sides & 2);
            bottom = bottom || (sides & 4);
            left = left || (sides & 8);
            return;
        }
        if (!animated.discrete)
            return;
        ComputedStyle const& from = *animated.discrete;
        for (PropertyCopy const& property : property_copies()) {
            if (property.name != animated.name)
                continue;
            property.copy(style, from);
            if (property.border_colors & 1)
                top = !from.border_top.current_color;
            if (property.border_colors & 2)
                right = !from.border_right.current_color;
            if (property.border_colors & 4)
                bottom = !from.border_bottom.current_color;
            if (property.border_colors & 8)
                left = !from.border_left.current_color;
            return;
        }
    }

    // The cascade over the rules matched for one target — the element's
    // own (with its style attribute) or one of its generated boxes — and,
    // when the box animates, again with what its animations and its
    // transitions come to over that first result.
    // A SMIL animation's values for a property, as the typed values CSS
    // animations combine: each written value computed over the box's base
    // style, as a presentation attribute of that value would be.
    struct SmilStyleOperations {
        using PathData = std::vector<svg::PathSegment>;
        struct Value {
            std::optional<AnimatedValue> typed;
            std::shared_ptr<ComputedStyle const> style; // the base style with the value declared
            // Path data (the d property), combined as SVG's path animation
            // has it: empty for none.
            std::optional<PathData> path;
        };

        // Path data with every coordinate absolute (the letters kept), and
        // back: a lowercase command's coordinates relative to where the path
        // stands again.
        static PathData with_absolute_coordinates(PathData data, bool to_absolute)
        {
            float x = 0, y = 0, start_x = 0, start_y = 0;
            for (svg::PathSegment& segment : data) {
                bool const relative = segment.command >= 'a' && segment.command <= 'z';
                char const kind = relative ? static_cast<char>(segment.command - 32) : segment.command;
                float const dx = relative ? (to_absolute ? x : -x) : 0;
                float const dy = relative ? (to_absolute ? y : -y) : 0;
                float end_x = x, end_y = y;
                auto const pair = [&](std::size_t at, bool end) {
                    float const absolute_x = to_absolute ? segment.values[at] + dx : segment.values[at];
                    float const absolute_y = to_absolute ? segment.values[at + 1] + dy : segment.values[at + 1];
                    segment.values[at] += dx;
                    segment.values[at + 1] += dy;
                    if (end) {
                        end_x = absolute_x;
                        end_y = absolute_y;
                    }
                };
                switch (kind) {
                case 'M':
                case 'L':
                case 'T':
                    pair(0, true);
                    break;
                case 'H': {
                    float const absolute = to_absolute ? segment.values[0] + dx : segment.values[0];
                    segment.values[0] += dx;
                    end_x = absolute;
                    break;
                }
                case 'V': {
                    float const absolute = to_absolute ? segment.values[0] + dy : segment.values[0];
                    segment.values[0] += dy;
                    end_y = absolute;
                    break;
                }
                case 'C':
                    pair(0, false);
                    pair(2, false);
                    pair(4, true);
                    break;
                case 'S':
                case 'Q':
                    pair(0, false);
                    pair(2, true);
                    break;
                case 'A':
                    pair(5, true);
                    break;
                default:
                    break;
                }
                if (kind == 'Z') {
                    x = start_x;
                    y = start_y;
                } else {
                    x = end_x;
                    y = end_y;
                    if (kind == 'M') {
                        start_x = x;
                        start_y = y;
                    }
                }
            }
            return data;
        }
        // Two paths of the same commands (absolute or relative, either way)
        // joined number by number in absolute coordinates, and written with
        // the first's letters or the second's. Nullopt when they differ.
        template <typename Joined>
        static std::optional<Value> joined_paths(PathData const& a, PathData const& b, bool first_letters, Joined const& joined)
        {
            if (a.size() != b.size())
                return std::nullopt;
            for (std::size_t i = 0; i < a.size(); ++i) {
                if ((a[i].command | 0x20) != (b[i].command | 0x20))
                    return std::nullopt;
            }
            PathData const from = with_absolute_coordinates(a, true);
            PathData const to = with_absolute_coordinates(b, true);
            PathData out = first_letters ? a : b;
            for (std::size_t i = 0; i < out.size(); ++i) {
                if (out[i].command == 'z')
                    out[i].command = 'Z';
                bool const arc = (out[i].command | 0x20) == 'a';
                for (std::size_t v = 0; v < out[i].values.size(); ++v) {
                    // (An arc's two flags are not numbers to join.)
                    if (arc && (v == 3 || v == 4))
                        continue;
                    out[i].values[v] = static_cast<float>(joined(static_cast<double>(from[i].values[v]), static_cast<double>(to[i].values[v])));
                }
            }
            Value value;
            value.path = with_absolute_coordinates(std::move(out), false);
            return value;
        }
        AnimatableProperty const* property;
        std::string const& name;
        KeyframeComputer& computer;

        void enter(svg::SmilFunction const&) { }
        bool interpolates() const { return property != nullptr; }
        std::optional<Value> parse(std::string_view written)
        {
            if (name == "d") {
                while (!written.empty() && is_tokenizer_whitespace(static_cast<unsigned char>(written.front())))
                    written.remove_prefix(1);
                while (!written.empty() && is_tokenizer_whitespace(static_cast<unsigned char>(written.back())))
                    written.remove_suffix(1);
                // Path data: all of it or the animation is in error; no
                // data is no path. inherit and its kin are the path the
                // style then has.
                Value value;
                bool keyword = false;
                for (std::string_view const wide : { "inherit", "initial", "unset", "revert", "revert-layer" })
                    keyword = keyword || ascii_ci_equals(written, wide);
                if (keyword) {
                    std::vector<Declaration> declarations = parse_declaration_list("d:" + std::string(written));
                    if (declarations.size() != 1)
                        return std::nullopt;
                    ComputedStyle const with = computer.computed_with(declarations[0]);
                    value.path = with.svg && with.svg->d ? svg::path_segments(*with.svg->d) : PathData {};
                } else {
                    if (!written.empty() && !svg::path_data_valid(written))
                        return std::nullopt;
                    value.path = svg::path_segments(written);
                }
                for (svg::PathSegment& segment : *value.path) {
                    if (segment.command == 'z')
                        segment.command = 'Z';
                }
                return value;
            }
            std::optional<std::string> const css = svg_presentation_declaration(name, written);
            if (!css)
                return std::nullopt;
            std::vector<Declaration> declarations = parse_declaration_list(name + ":" + *css);
            if (declarations.size() != 1)
                return std::nullopt;
            // Whether the property takes the value, remembered: an
            // animation asks about the same few values at every frame.
            thread_local std::unordered_map<std::string, bool> known;
            std::string key = name + ":" + *css;
            auto found = known.find(key);
            if (found == known.end()) {
                if (known.size() > 4096)
                    known.clear();
                found = known.emplace(std::move(key), declaration_is_supported(name, declarations[0].value)).first;
            }
            if (!found->second)
                return std::nullopt;
            Value value;
            value.style = std::make_shared<ComputedStyle const>(computer.computed_with(declarations[0]));
            if (property) {
                value.typed = read_animated(*property, *value.style);
                // currentcolor is the element's color at this moment.
                if (!value.typed && is_current_color(*property, *value.style)) {
                    if (AnimatableProperty const* const color = animatable_property("color"))
                        value.typed = read_animated(*color, *value.style);
                }
            }
            return value;
        }
        // SMIL combines colors channel by channel as they are written,
        // alpha among them (SVG Animations: a color is four numbers), where
        // CSS would weigh the channels by alpha.
        static bool colors(Value const& a, Value const& b)
        {
            return a.typed && b.typed && a.typed->kind == AnimatedValue::Kind::Color && b.typed->kind == AnimatedValue::Kind::Color;
        }
        template <typename Joined>
        static Value joined_colors(Value const& a, Value const& b, Joined const& joined)
        {
            AnimatedValue out = *a.typed;
            out.r = joined(a.typed->r, b.typed->r);
            out.g = joined(a.typed->g, b.typed->g);
            out.b = joined(a.typed->b, b.typed->b);
            out.a = joined(a.typed->a, b.typed->a);
            return Value { out, nullptr, std::nullopt };
        }
        std::optional<Value> interpolate(Value const& a, Value const& b, double p)
        {
            if (a.path && b.path) {
                if (a.path->empty() && b.path->empty())
                    return a;
                // (Written with the letters of the value it is on its way to.)
                return joined_paths(*a.path, *b.path, false, [p](double from, double to) { return from + (to - from) * p; });
            }
            if (!property || !a.typed || !b.typed)
                return std::nullopt;
            // (visibility has an interpolation rule of CSS's own; to SMIL
            // it is a keyword, taken one value at a time.)
            if (a.typed->kind == AnimatedValue::Kind::Visibility)
                return std::nullopt;
            if (colors(a, b))
                return joined_colors(a, b, [p](double from, double to) { return from + (to - from) * p; });
            std::optional<AnimatedValue> between = interpolate_animated(*property, *a.typed, *b.typed, p);
            return between ? std::optional<Value>(Value { std::move(between), nullptr, std::nullopt }) : std::nullopt;
        }
        std::optional<Value> accumulate(Value const& a, Value const& b, double count)
        {
            if (a.path && b.path) {
                if (b.path->empty())
                    return a;
                if (a.path->empty())
                    return std::nullopt;
                return joined_paths(*a.path, *b.path, true, [count](double under, double more) { return under + more * count; });
            }
            if (!property || !a.typed || !b.typed)
                return std::nullopt;
            if (colors(a, b))
                return joined_colors(a, b, [count](double under, double more) { return under + more * count; });
            std::optional<AnimatedValue> sum = accumulate_animated(*property, *a.typed, *b.typed, count);
            return sum ? std::optional<Value>(Value { std::move(sum), nullptr, std::nullopt }) : std::nullopt;
        }
        std::optional<Value> add(Value const& under, Value const& value)
        {
            if (under.path && value.path) {
                // No path adds nothing, and nothing is added to no path.
                if (value.path->empty() || under.path->empty())
                    return under;
                return joined_paths(*under.path, *value.path, true, [](double below, double more) { return below + more; });
            }
            if (!property || !under.typed || !value.typed)
                return std::nullopt;
            if (colors(under, value))
                return joined_colors(under, value, [](double below, double more) { return below + more; });
            std::optional<AnimatedValue> sum = add_animated(*property, *under.typed, *value.typed);
            return sum ? std::optional<Value>(Value { std::move(sum), nullptr, std::nullopt }) : std::nullopt;
        }
        std::optional<double> distance(Value const& a, Value const& b)
        {
            if (!a.typed || !b.typed || a.typed->kind != b.typed->kind)
                return std::nullopt;
            switch (a.typed->kind) {
            case AnimatedValue::Kind::Number:
                return std::abs(a.typed->number - b.typed->number);
            case AnimatedValue::Kind::Length:
                return std::abs(a.typed->px - b.typed->px) + std::abs(a.typed->percent - b.typed->percent);
            case AnimatedValue::Kind::Color:
                return std::sqrt((a.typed->r - b.typed->r) * (a.typed->r - b.typed->r) + (a.typed->g - b.typed->g) * (a.typed->g - b.typed->g)
                    + (a.typed->b - b.typed->b) * (a.typed->b - b.typed->b));
            default:
                return std::nullopt;
            }
        }
    };

    // What the SMIL animations of a box's properties come to over its base
    // style, one value a property (a shorthand's, one for each longhand).
    std::vector<AnimatedProperty> smil_properties(std::vector<svg::SmilSandwich> const& sandwiches, ComputedStyle const& base,
        KeyframeComputer& computer)
    {
        std::vector<AnimatedProperty> out;
        for (svg::SmilSandwich const& sandwich : sandwiches) {
            SmilStyleOperations operations { animatable_property(sandwich.attribute), sandwich.attribute, computer };
            SmilStyleOperations::Value underlying;
            if (sandwich.attribute == "d")
                underlying.path = base.svg && base.svg->d ? svg::path_segments(*base.svg->d) : SmilStyleOperations::PathData {};
            else if (operations.property)
                underlying.typed = read_animated(*operations.property, base);
            std::optional<SmilStyleOperations::Value> value = svg::compose(sandwich, std::optional(underlying), operations);
            if (!value)
                continue;
            if (value->path) {
                // Path data goes in as the declaration it amounts to.
                std::vector<Declaration> parsed = parse_declaration_list(
                    value->path->empty() ? std::string("d:none") : "d:path(\"" + svg::path_segments_text(*value->path) + "\")");
                if (parsed.size() != 1)
                    continue;
                value->style = std::make_shared<ComputedStyle const>(computer.computed_with(parsed[0]));
                value->typed.reset();
            }
            if (value->typed && operations.property) {
                AnimatedProperty animated;
                animated.name = sandwich.attribute;
                animated.property = operations.property;
                animated.value = value->typed;
                out.push_back(std::move(animated));
            } else if (value->style) {
                std::vector<std::string_view> const* const longhands = shorthand_longhands(sandwich.attribute);
                std::vector<std::string_view> const own { sandwich.attribute };
                for (std::string_view const longhand : longhands ? *longhands : own) {
                    AnimatedProperty animated;
                    animated.name = std::string(longhand);
                    animated.discrete = value->style;
                    out.push_back(std::move(animated));
                }
            }
        }
        return out;
    }

    ComputedStyle cascade(std::size_t target, dom::Element const& element, ComputedStyle const& given_parent,
        bool with_style_attribute)
    {
        // What an anchored parent's lengths came to is what a child inherits.
        std::optional<ComputedStyle> settled_parent;
        if (set.reads_anchors && given_parent.out_of_flow() && style_reads_anchor(given_parent)) {
            dom::Node const* const above = target == 0 ? dom::flat_parent(element) : &element;
            AnchorResult const* const at = above && above->is_element() ? set.anchor_result(static_cast<dom::Element const&>(*above), 0) : nullptr;
            if (at && at->used) {
                settled_parent = given_parent;
                write_settled(*settled_parent, *at->used);
            }
        }
        ComputedStyle const& parent = settled_parent ? *settled_parent : given_parent;
        ComputedStyle base = cascade_with(target, element, parent, with_style_attribute, nullptr);
        if (target > 2 && target != 9)
            return base;
        // SMIL animations of the element's properties (SVG Animations
        // §2.11): over its base style, as declarations after its style
        // attribute's; CSS animations and transitions then run over that.
        std::vector<AnimatedProperty> smil;
        if (target == 0 && element.document().smil) {
            svg::SmilTimeline const* const timeline = svg::SmilTimeline::find(element.document());
            if (std::vector<svg::SmilSandwich> const* const sandwiches = timeline->property_sandwiches(element)) {
                KeyframeContext context(*this, base, parent, target, element);
                smil = smil_properties(*sandwiches, base, context);
                if (!smil.empty()) {
                    AnimatedLayers const layers { nullptr, nullptr, &smil };
                    base = cascade_with(target, element, parent, with_style_attribute, &layers);
                    // A value may read the parent (inherit, em, currentColor).
                    base.inherits_explicitly = true;
                }
            }
        }
        // An anchored box: the styles of its fallbacks, and its own with the
        // one layout chose in it (css-anchor-position-1 §6.5).
        int const box = target == 9 ? 3 : static_cast<int>(target);
        bool const anchored = base.out_of_flow() && (!anchor_style_of(base).fallbacks.empty() || style_reads_anchor(base));
        std::shared_ptr<ComputedStyle const> judged;
        AnchorResult const* const placed = anchored ? set.anchor_result(element, box) : nullptr;
        AnchorStyle::Fallback fallback;
        std::vector<Declaration> const* option = nullptr;
        if (anchored) {
            set.reads_anchors = true;
            give_position_tries(target, element, base, parent, with_style_attribute);
            if (previous_styles && target == 0 && set.settling == RuleSet::Settling::No && record_before)
                keep_from_before(element);
            AnchorStyle const& own = anchor_style_of(base);
            if (placed && placed->option >= 0 && static_cast<std::size_t>(placed->option) < own.fallbacks.size()) {
                std::size_t const i = static_cast<std::size_t>(placed->option);
                fallback = own.fallbacks[i];
                ComputedStyle const* const tried = i < own.tries.size() ? own.tries[i].get() : nullptr;
                if (fallback.name.empty() || tried) {
                    option = position_try_named(fallback.name, own.fallbacks_tree);
                    judged = std::make_shared<ComputedStyle const>(base);
                    base = *position_option_style(tried ? *tried : base, base, fallback, placed->cb_mode, placed->cb_rtl);
                    edit_anchor_style(base, [&](AnchorStyle& s) {
                        s.applied = placed->option;
                        s.base = judged;
                    });
                }
            }
        }
        DocumentAnimations* animations = DocumentAnimations::find(element.document());
        PseudoElement const pseudo = target == 1 ? PseudoElement::Before
            : target == 2                       ? PseudoElement::After
            : target == 9                       ? PseudoElement::Backdrop
                                                : PseudoElement::None;
        // The style change event for the box's CSS animations, before what
        // they come to is sampled (css-animations-1 §3).
        if (base.animation || (animations && animations->has_css_animations(element, pseudo))) {
            animations = &DocumentAnimations::of(element.document());
            animations->update_css_animations(const_cast<dom::Element&>(element), pseudo, base,
                [&](std::string const& name) { return keyframes_named(element, name); });
        }
        // And for its transitions, from the style it had before this one
        // (css-transitions-1 §3).
        if (base.transition || (animations && animations->has_transitions(element, pseudo))) {
            animations = &DocumentAnimations::of(element.document());
            ComputedStyle const* before = previous_style(element, target);
            // A box that had no style before, or was not displayed, starts
            // from its starting style (css-transitions-2 §3.3), where a rule
            // gives it one.
            std::optional<ComputedStyle> first;
            if (set.has_starting && base.transition && !base.undisplayed && base.display != Display::None
                && (!before || before->undisplayed || before->display == Display::None)
                && std::any_of(matched_rules[target].begin(), matched_rules[target].end(),
                    [](MatchedRule const& matched) { return matched.rules->rules[matched.rule].starting; })) {
                starting = true;
                first = cascade_with(target, element, parent, with_style_attribute, nullptr, false, option);
                starting = false;
                before = &*first;
            }
            // An anchored box's lengths, and which fallback it is in, are
            // known once it is laid out: its transitions wait for that.
            if (anchored && set.settling != RuleSet::Settling::Commit && !base.undisplayed && base.display != Display::None && !parent.undisplayed) {
                auto const own_of = [](ComputedStyle const& style) -> ComputedStyle const& {
                    return style.anchor && style.anchor->base ? *style.anchor->base : style;
                };
                if (before && first_style_difference(own_of(*before), judged ? *judged : base))
                    set.transitions_waiting.insert(&element);
            } else {
                std::optional<ComputedStyle> settled_before;
                std::optional<ComputedStyle> settled_after;
                if (AnchorResult const* const was = before && set.reads_anchors ? set.anchor_result(element, box, true) : nullptr;
                    was && was->used && style_reads_anchor(*before)) {
                    settled_before = *before;
                    write_settled(*settled_before, *was->used);
                    before = &*settled_before;
                }
                if (placed && placed->settled && style_reads_anchor(base)) {
                    settled_after = base;
                    write_settled(*settled_after, *placed->settled);
                }
                KeyframeContext names(*this, base, parent, target, element);
                animations->update_transitions(const_cast<dom::Element&>(element), pseudo, before, settled_after ? *settled_after : base, names,
                    !parent.undisplayed);
            }
        }
        if (!animations || !animations->animates(element, pseudo))
            return base;
        KeyframeContext context(*this, base, parent, target, element);
        std::vector<AnimatedProperty> animated = animations->sample(element, pseudo, base, context, false);
        std::vector<AnimatedProperty> const transitioned = animations->sample(element, pseudo, base, context, true);
        if (animated.empty() && transitioned.empty())
            return base;
        AnimatedLayers const layers { &animated, &transitioned, smil.empty() ? nullptr : &smil };
        ComputedStyle style = cascade_with(target, element, parent, with_style_attribute, &layers, false, option);
        if (anchored) {
            if (judged) {
                // The fallback flips what is under the animations, not them.
                ComputedStyle turned = *position_option_style(style, style, fallback, placed->cb_mode, placed->cb_rtl);
                for (std::vector<AnimatedProperty> const* const list : { std::as_const(layers.animations), std::as_const(layers.transitions) }) {
                    for (AnimatedProperty const& property : *list) {
                        if (!property.custom)
                            copy_longhand(property.name, turned, style);
                    }
                }
                style = std::move(turned);
            }
            AnchorStyle const& own = anchor_style_of(judged ? *judged : base);
            std::shared_ptr<ComputedStyle const> const without = judged ? judged : std::make_shared<ComputedStyle const>(base);
            edit_anchor_style(style, [&](AnchorStyle& s) {
                s.tries = own.tries;
                s.applied = judged ? placed->option : -1;
                s.base = without;
            });
        }
        // A keyframe may read the parent (inherit, em, currentColor): a box
        // that animates is computed again whenever its parent is.
        style.inherits_explicitly = true;
        return style;
    }

    struct AnimatedLayers {
        std::vector<AnimatedProperty> const* animations = nullptr;
        std::vector<AnimatedProperty> const* transitions = nullptr;
        std::vector<AnimatedProperty> const* smil = nullptr;
    };

    // The properties that apply to ::first-line (css-pseudo-4 §2.3.1: the
    // font, color, opacity and background ones, and the inline typographic
    // ones), and ::first-letter's besides (§3.1.1: its box — margins,
    // padding, borders, box-shadow — and float). A declaration of any other
    // is passed by in the pseudo-element's cascade, so the property is what
    // the element has, as every engine does it. Custom properties apply.
    static bool applies_to_first_line_or_letter(std::string_view written, bool letter)
    {
        std::string name(written);
        for (char& c : name)
            c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        if (name.starts_with("--"))
            return true;
        std::string_view family = name;
        if (family.starts_with("-webkit-"))
            family.remove_prefix(8);
        auto const is_or_under = [&](std::string_view base) {
            return family == base || (family.size() > base.size() && family.starts_with(base) && family[base.size()] == '-');
        };
        for (std::string_view const base : { "font", "background", "text-decoration", "text-emphasis", "text-underline" })
            if (is_or_under(base))
                return true;
        for (std::string_view const one : { "color", "opacity", "letter-spacing", "word-spacing", "line-height",
                 "text-shadow", "text-transform", "text-justify", "vertical-align", "ruby-position", "text-fill-color",
                 "text-stroke", "text-stroke-color", "text-stroke-width" })
            if (family == one)
                return true;
        if (!letter)
            return false;
        for (std::string_view const base : { "margin", "padding", "border" })
            if (is_or_under(base))
                return true;
        return family == "box-shadow" || family == "float" || family == "initial-letter";
    }

    // The properties that apply to a highlight (css-pseudo-4 §3.2): the
    // colors, the decorations and the shadows. Custom properties apply.
    static bool applies_to_highlight(std::string_view written)
    {
        std::string name(written);
        for (char& c : name)
            c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
        for (std::string_view const one : { "color", "background", "background-color", "text-shadow", "text-underline-position", "text-underline-offset",
                 "stroke-color", "fill-color", "stroke-width", "stroke", "fill", "-webkit-text-fill-color", "-webkit-text-stroke-color",
                 "-webkit-text-stroke-width", "-webkit-text-stroke" }) {
            if (name == one)
                return true;
        }
        return name.starts_with("--") || name.starts_with("text-decoration") || name.starts_with("text-emphasis");
    }

    // The properties that apply to ::marker (css-lists-3 §3.1.1): the font
    // and text ones that shape its text, its color, its content, its
    // direction and bidi, the counters, animations and transitions. Its box
    // is the engine's: no size, margin or background of an author's reaches
    // it. Custom properties apply.
    static bool applies_to_marker(std::string_view written)
    {
        std::string name(written);
        for (char& c : name)
            c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        if (name.starts_with("--"))
            return true;
        std::string_view const family = name;
        auto const is_or_under = [&](std::string_view base) {
            return family == base || (family.size() > base.size() && family.starts_with(base) && family[base.size()] == '-');
        };
        for (std::string_view const base : { "font", "white-space", "text-emphasis", "text-wrap", "animation", "transition", "counter" })
            if (is_or_under(base))
                return true;
        for (std::string_view const one : { "color", "content", "direction", "unicode-bidi", "text-combine-upright", "text-transform",
                 "text-shadow", "letter-spacing", "word-spacing", "line-height", "tab-size", "quotes", "cursor", "hyphens",
                 "line-break", "word-break", "overflow-wrap", "text-decoration-skip-ink", "all" })
            if (family == one)
                return true;
        return false;
    }

    // The styles the keywords that roll the cascade back read, for one box:
    // each the cascade of some of the box's declarations, kept by which (their
    // places), since several keywords often roll back to the same ones.
    struct RolledBack {
        struct Kept {
            std::vector<std::uint32_t> places;
            ComputedStyle style;
            bool made = false; // false while its own cascade is still running
        };
        std::deque<Kept> kept;
        // All of the box's declarations, sorted: what each rollback leaves
        // is some of these, whichever cascade meets its keyword.
        std::vector<MatchedDeclaration> const* all = nullptr;
        // What the page's own declarations say of a control's look, which
        // every one of these styles shares with the box's.
        bool author_border = false;
        bool author_background = false;
        bool author_decorated = false;
    };

    // `user_agent_alone`: the cascade of the built-in sheet's declarations
    // and no others, as they stand before anything follows from them — what
    // `revert` in a keyframe rolls back to.
    // Whether the rules inside @starting-style are in the cascade: while the
    // style a box starts its first transitions from is made.
    bool starting = false;

    ComputedStyle cascade_with(std::size_t target, dom::Element const& element, ComputedStyle const& parent,
        bool with_style_attribute, AnimatedLayers const* layers, bool user_agent_alone = false,
        std::vector<Declaration> const* position_option = nullptr)
    {
        styling = &element;
        styling_pseudo = target != 0;
        if (user_agent_alone) {
            with_style_attribute = false;
            layers = nullptr;
        }

        std::vector<MatchedDeclaration> matched;
        for (MatchedRule const& matched_rule : matched_rules[target]) {
            CompiledRule const& rule = matched_rule.rules->rules[matched_rule.rule];
            if (user_agent_alone && !rule.user_agent)
                continue;
            if (rule.starting && !starting)
                continue;
            Specificity const specificity = scratch_of(*matched_rule.rules).best[target][matched_rule.rule];
            for (Declaration const& declaration : *rule.declarations) {
                if ((target == 3 || target == 5) && !applies_to_first_line_or_letter(declaration.name, target == 3))
                    continue;
                if (target == 6 && !applies_to_marker(declaration.name))
                    continue;
                if (target == 10 && !applies_to_highlight(declaration.name))
                    continue;
                MatchedDeclaration entry;
                entry.declaration = &declaration;
                entry.rule = &rule;
                entry.of_sheet = true;
                entry.base = rule.base.get();
                entry.specificity = specificity;
                entry.proximity = scratch_of(*matched_rule.rules).proximity[target][matched_rule.rule];
                entry.order = rule.order;
                entry.layer = rule.layer;
                entry.context = matched_rule.context;
                if (rule.user_agent) {
                    entry.rank = static_cast<int>(declaration.important
                            ? CascadeRank::UserAgentImportant
                            : CascadeRank::UserAgentNormal);
                } else if (rule.user) {
                    entry.rank = static_cast<int>(declaration.important
                            ? CascadeRank::UserImportant
                            : CascadeRank::UserNormal);
                } else {
                    entry.rank = static_cast<int>(declaration.important
                            ? CascadeRank::AuthorImportant
                            : CascadeRank::AuthorNormal);
                }
                matched.push_back(entry);
            }
        }

        OwnDeclarations attribute_declarations;
        dom::Attr const* style_attribute
            = with_style_attribute ? element.find_attribute("style") : nullptr;
        // A style attribute the page's policy refuses is not there; one
        // element.style wrote is not inline style and always is.
        if (style_attribute && !style_attribute->from_cssom && set.attribute_check
            && !set.attribute_check(element, style_attribute->value))
            style_attribute = nullptr;
        if (style_attribute) {
            attribute_declarations = set.shared.declarations_of(style_attribute->value);
            int order = 1 << 20;
            for (Declaration const& declaration : *attribute_declarations) {
                MatchedDeclaration entry;
                entry.declaration = &declaration;
                entry.rule = attribute_declarations.get();
                entry.base = set.document_url ? &*set.document_url : nullptr;
                entry.order = order++;
                entry.rank = static_cast<int>(declaration.important
                        ? CascadeRank::StyleAttributeImportant
                        : CascadeRank::StyleAttributeNormal);
                matched.push_back(entry);
            }
        }

        // The element's presentational attributes: author declarations of
        // no specificity, ahead of every author rule.
        OwnDeclarations hint_declarations;
        if (with_style_attribute) {
            std::string const hints = presentational_hints(element);
            if (!hints.empty()) {
                hint_declarations = set.shared.declarations_of(hints);
                for (Declaration const& declaration : *hint_declarations) {
                    MatchedDeclaration entry;
                    entry.declaration = &declaration;
                    entry.rule = hint_declarations.get();
                    entry.base = set.document_url ? &*set.document_url : nullptr;
                    entry.order = -1;
                    // Below every author layer (css-cascade-5 §6.4.4).
                    entry.layer = -1;
                    entry.rank = static_cast<int>(CascadeRank::AuthorNormal);
                    matched.push_back(entry);
                }
            }
        }

        if (position_option) {
            int order = 0;
            for (Declaration const& declaration : *position_option) {
                MatchedDeclaration entry;
                entry.declaration = &declaration;
                entry.rule = position_option;
                entry.order = order++;
                entry.rank = static_cast<int>(CascadeRank::PositionTry);
                matched.push_back(entry);
            }
        }

        // What the box's animations and transitions come to, each in its
        // own origin; a custom property's is a declaration like any other.
        std::vector<Declaration> animated_names;
        if (layers) {
            animated_names.reserve((layers->animations ? layers->animations->size() : 0)
                + (layers->transitions ? layers->transitions->size() : 0) + (layers->smil ? layers->smil->size() : 0));
            int smil_order = 1 << 21;
            auto const add = [&](std::vector<AnimatedProperty> const& properties, CascadeRank rank) {
                for (AnimatedProperty const& property : properties) {
                    MatchedDeclaration entry;
                    entry.rank = static_cast<int>(rank);
                    // (SMIL's: after every declaration of the style attribute.)
                    if (rank == CascadeRank::StyleAttributeNormal)
                        entry.order = smil_order++;
                    if (property.custom) {
                        entry.declaration = &*property.custom;
                    } else {
                        Declaration name;
                        name.name = property.name;
                        animated_names.push_back(std::move(name));
                        entry.declaration = &animated_names.back();
                        entry.animated = &property;
                    }
                    matched.push_back(entry);
                }
            };
            if (layers->smil)
                add(*layers->smil, CascadeRank::StyleAttributeNormal);
            if (layers->animations)
                add(*layers->animations, CascadeRank::Animation);
            if (layers->transitions)
                add(*layers->transitions, CascadeRank::Transition);
        }

        std::stable_sort(matched.begin(), matched.end(), cascades_before);
        for (std::size_t at = 0; at < matched.size(); ++at)
            matched[at].place = static_cast<std::uint32_t>(at);
        RolledBack rolled_back;
        rolled_back.all = &matched;

        // A button the page gives a background or a border of its own is
        // drawn from its CSS alone, without the built-in face: what the
        // page said, not the built-in sheet (Chromium's hasAuthorBackground
        // and hasAuthorBorder, WebKit's the same).
        // The same for the other controls; an animation's or a transition's
        // values are not the page's own look (HTML's widgets: the author level).
        bool const control = target == 0 && (element.is_html("button") || element.is_html("input") || element.is_html("select")
            || element.is_html("textarea") || element.is_html("progress") || element.is_html("meter")
            || element.is_html("option") || element.is_html("optgroup"));
        // (A piece of a control too: the page's thumb, track or button.)
        if (control || target >= 7) {
            for (MatchedDeclaration const& entry : matched) {
                if (entry.rank == static_cast<int>(CascadeRank::UserAgentNormal)
                    || entry.rank == static_cast<int>(CascadeRank::UserAgentImportant)
                    || entry.rank == static_cast<int>(CascadeRank::UserNormal)
                    || entry.rank == static_cast<int>(CascadeRank::UserImportant)
                    || entry.rank == static_cast<int>(CascadeRank::Animation)
                    || entry.rank == static_cast<int>(CascadeRank::Transition))
                    continue;
                // One that rolls back says nothing of its own.
                if (rollback_keyword(entry.declaration->value) != Rollback::None)
                    continue;
                std::string const name = lowercase_name(entry.declaration->name);
                bool const border = name.starts_with("border") && name != "border-collapse"
                    && name != "border-spacing";
                // css-ui-4 §7.3, the appearance-disabling properties: how a
                // background repeats or blends is not among them.
                bool const background = name.starts_with("background") && name != "background-repeat"
                    && name != "background-blend-mode";
                if (border || name == "all")
                    rolled_back.author_border = true;
                if (background || name == "all")
                    rolled_back.author_background = true;
                if (border || background || name == "all")
                    rolled_back.author_decorated = true;
            }
        }
        // A style another element's cascade already came to is taken, where
        // this one's would read nothing that one's did not (SharedStyles).
        Unshared why = Unshared::Shared;
        if (g_style_sharing == 0 || user_agent_alone || layers || position_option || target > 2 || matched.empty())
            why = Unshared::NotAsked;
        else if (!element.parent() || element.parent()->type() == dom::NodeType::Document)
            why = Unshared::Root;
        else if (target == 0 && element.in_top_layer())
            why = Unshared::NotAsked; // which modal dialog blocks the page is not in the rules
        else if (declared_language(element))
            why = Unshared::Language;
        bool const may_share = why == Unshared::Shared;
        SharedStyles& shared = set.shared;
        std::uint64_t shared_key = 0;
        std::size_t kind = target;
        if (may_share) {
            // What the kept styles were made under, once a resolution; the
            // root's font, which a resolution settles on its way, each time.
            if (!shared_checked) {
                shared_checked = true;
                std::uint64_t const registrations = script_registrations(element.document())
                    ? script_registrations_version(element.document()) + 1
                    : 0;
                if (shared.generation != set.generation || shared.registrations != registrations) {
                    shared.forget();
                    shared.generation = set.generation;
                    shared.registrations = registrations;
                }
            }
            if (shared.root_font_size != root_font_size || !(shared.root_line == root_line) || shared.root_vertical != root_vertical) {
                shared.forget();
                shared.root_font_size = root_font_size;
                shared.root_line = root_line;
                shared.root_vertical = root_vertical;
            }
            // What a control's cascade reads of the element: whether it is
            // one (the page's say on its look), and whether it takes text.
            kind = target | (control ? 8u : 0u) | (control && takes_text(element) ? 16u : 0u);
            shared_key = 1469598103934665603ull ^ kind;
            for (MatchedDeclaration const& entry : matched) {
                shared_key = (shared_key ^ reinterpret_cast<std::uintptr_t>(entry.declaration)) * 1099511628211ull;
                shared_key = (shared_key ^ static_cast<std::uint32_t>(entry.context)) * 1099511628211ull;
            }
            auto const [first, last] = shared.kept.equal_range(shared_key);
            for (auto at = first; at != last; ++at) {
                SharedStyle const& kept = at->second;
                if (kept.kind != kind || kept.declarations.size() != matched.size())
                    continue;
                bool same_declarations = true;
                for (std::size_t i = 0; same_declarations && i < matched.size(); ++i)
                    same_declarations = kept.declarations[i].first == matched[i].declaration && kept.declarations[i].second == matched[i].context;
                if (!same_declarations || !hand_down_the_same(*kept.parent, parent))
                    continue;
                if (kept.reads_whole_parent && first_style_difference(*kept.parent, parent))
                    continue;
                ComputedStyle style = kept.style;
                ++g_styles_shared;
                // As the cascade would have left the resolver.
                inherited_weight = parent.font_weight;
                parent_ratios = FontRatios(parent);
                outer_line = parent.line_height;
                outer_line_font_size = parent.font_size;
                own_ratios = kept.own_ratios;
                styled_line = kept.styled_line;
                styled_line_font_size = kept.styled_line_font_size;
                if (g_style_sharing == 2) {
                    // The check: the cascade run all the same, and compared.
                    RolledBack again;
                    again.all = &matched;
                    again.author_border = rolled_back.author_border;
                    again.author_background = rolled_back.author_background;
                    again.author_decorated = rolled_back.author_decorated;
                    KeptMembers const left(*this);
                    ComputedStyle const own = cascade_sorted(target, element, parent, matched, again);
                    if (!(styled_line == kept.styled_line) || styled_line_font_size != kept.styled_line_font_size) {
                        ++g_styles_shared_wrongly;
                        std::cerr << "style sharing: <" << element.local_name() << "> target " << target
                                  << " was given another's style, whose cascade left another line height behind\n";
                    }
                    if (std::optional<std::string_view> const field = first_style_difference(own, style)) {
                        ++g_styles_shared_wrongly;
                        std::cerr << "style sharing: <" << element.local_name() << "> target " << target << " was given another's style, which differs from its own in "
                                  << *field << "\n";
                        style = own;
                    }
                }
                finish_cascade(style, target, element, parent);
                return style;
            }
        }
        std::size_t const reads_before = element_reads;
        cascade_rolled_back = false;
        ComputedStyle style = cascade_sorted(target, element, parent, matched, rolled_back);
        if (may_share) {
            if (cascade_rolled_back)
                why = Unshared::RolledBack;
            else if (element_reads != reads_before)
                why = Unshared::ReadsItsPlace;
            else if (own_ratios.asked_a_face() || parent_ratios.asked_a_face())
                why = Unshared::MeasuresAFace;
        }
        if (why == Unshared::Shared) {
            // (Bounded: past this many a page's set starts over.)
            if (shared.kept.size() >= 8192)
                shared.forget();
            SharedStyle kept;
            kept.kind = kind;
            kept.declarations.reserve(matched.size());
            for (MatchedDeclaration const& entry : matched)
                kept.declarations.emplace_back(entry.declaration, entry.context);
            kept.attribute = attribute_declarations;
            kept.hints = hint_declarations;
            kept.reads_whole_parent = style.inherits_explicitly;
            if (!shared.last_parent || !hand_down_the_same(*shared.last_parent, parent)
                || (kept.reads_whole_parent && first_style_difference(*shared.last_parent, parent)))
                shared.last_parent = std::make_shared<ComputedStyle const>(parent);
            kept.parent = shared.last_parent;
            kept.style = style;
            kept.own_ratios = own_ratios;
            kept.styled_line = styled_line;
            kept.styled_line_font_size = styled_line_font_size;
            shared.kept.emplace(shared_key, std::move(kept));
            ++g_styles_kept_to_share;
        } else if (why != Unshared::NotAsked) {
            ++g_styles_unshared[static_cast<std::size_t>(why)];
        }
        if (!user_agent_alone)
            finish_cascade(style, target, element, parent);
        return style;
    }

    // Where a declaration's cascade layer stands among a box's, for
    // revert-layer (css-cascade-5 §7.3.5): the origin whatever the
    // importance, then the tree, a style attribute above the rules, then the
    // layer. The animations are a layer of their own above the author's.
    static std::array<int, 4> layer_standing(MatchedDeclaration const& entry)
    {
        switch (static_cast<CascadeRank>(entry.rank)) {
        case CascadeRank::UserAgentNormal:
        case CascadeRank::UserAgentImportant:
            return { 0, 0, 0, 0 };
        case CascadeRank::UserNormal:
        case CascadeRank::UserImportant:
            return { 0, 1, 0, entry.layer };
        case CascadeRank::AuthorNormal:
        case CascadeRank::AuthorImportant:
            return { 1, entry.context, 0, entry.layer };
        case CascadeRank::StyleAttributeNormal:
        case CascadeRank::StyleAttributeImportant:
            return { 1, entry.context, 1, 0 };
        case CascadeRank::PositionTry:
            return { 2, -1, 0, 0 };
        case CascadeRank::Animation:
            return { 2, 0, 0, 0 };
        case CascadeRank::Transition:
            return { 3, 0, 0, 0 };
        }
        return { 0, 0, 0, 0 };
    }

    // What is left of a box's sorted declarations when the one at `at` rolls
    // the cascade back (css-cascade-5 §7.3.4 to §7.3.6); nothing when what
    // is left says nothing, which is the keyword `unset`.
    static std::optional<std::vector<MatchedDeclaration>> left_by_rollback(std::vector<MatchedDeclaration> const& all,
        std::size_t at, Rollback kind)
    {
        MatchedDeclaration const& entry = all[at];
        CascadeRank const rank = static_cast<CascadeRank>(entry.rank);
        bool const user_agent = rank == CascadeRank::UserAgentNormal || rank == CascadeRank::UserAgentImportant;
        // An animation's value is in no rule: revert-rule is revert-layer there.
        if (kind == Rollback::Rule && !entry.rule)
            kind = Rollback::Layer;
        std::vector<MatchedDeclaration> left;
        if (kind == Rollback::Origin) {
            // To the origin before: from the built-in sheet there is none;
            // from the user's, the built-in sheet's normal declarations;
            // from the author's (its animations with it), those and the
            // user's, which sort first.
            if (user_agent)
                return std::nullopt;
            bool const user = rank == CascadeRank::UserNormal || rank == CascadeRank::UserImportant;
            for (MatchedDeclaration const& other : all) {
                if (origin_class(other.rank) > (user ? 0 : 1))
                    break;
                left.push_back(other);
            }
        } else if (kind == Rollback::Layer) {
            // To the layer before: as if the layer had no rules, nor
            // anything else that sorts between its normal declarations and
            // its important ones. That is every declaration of a layer
            // standing lower, the important ones too: so an important
            // declaration in a style attribute rolls back the attribute and
            // the animations, and no important author rule.
            if (user_agent)
                return std::nullopt;
            std::array<int, 4> const standing = layer_standing(entry);
            for (MatchedDeclaration const& other : all) {
                if (layer_standing(other) < standing)
                    left.push_back(other);
            }
        } else {
            // As if the rule were not there: what sorts ahead, without the
            // rule's other declarations.
            for (std::size_t i = 0; i < at; ++i) {
                if (all[i].rule != entry.rule)
                    left.push_back(all[i]);
            }
        }
        if (left.empty())
            return std::nullopt;
        return left;
    }

    // The style the declaration at `place` among all the box's rolls back
    // to, or null for none (then it is unset). A rollback that comes round
    // to a cascade still running — one keyword rolling back to another that
    // rolls back to the first — is none.
    ComputedStyle const* rolled_back_style(std::size_t target, dom::Element const& element, ComputedStyle const& parent,
        std::size_t place, Rollback kind, RolledBack& rolled_back)
    {
        std::optional<std::vector<MatchedDeclaration>> const left = left_by_rollback(*rolled_back.all, place, kind);
        if (!left)
            return nullptr;
        std::vector<std::uint32_t> places;
        places.reserve(left->size());
        for (MatchedDeclaration const& entry : *left)
            places.push_back(entry.place);
        for (RolledBack::Kept const& kept : rolled_back.kept) {
            if (kept.places == places)
                return kept.made ? &kept.style : nullptr;
        }
        rolled_back.kept.emplace_back();
        RolledBack::Kept& kept = rolled_back.kept.back();
        kept.places = std::move(places);
        kept.style = cascade_sorted(target, element, parent, *left, rolled_back);
        kept.made = true;
        return &kept.style;
    }

    // The cascade of a box's sorted declarations, or of those left of them
    // by a rollback: first the styles its own rollbacks read, each a cascade
    // of fewer, then the declarations in order. A keyword that only shows
    // once a var() is read is met on the way, and the declarations are gone
    // through again with what it rolls back to.
    ComputedStyle cascade_sorted(std::size_t target, dom::Element const& element, ComputedStyle const& parent,
        std::vector<MatchedDeclaration> const& matched, RolledBack& rolled_back)
    {
        std::vector<Rollback> rolls(matched.size(), Rollback::None);
        std::vector<ComputedStyle const*> rolled(matched.size(), nullptr);
        for (std::size_t at = 0; at < matched.size(); ++at) {
            if (matched[at].animated)
                continue;
            rolls[at] = rollback_keyword(matched[at].declaration->value);
            if (rolls[at] != Rollback::None) {
                cascade_rolled_back = true;
                rolled[at] = rolled_back_style(target, element, parent, matched[at].place, rolls[at], rolled_back);
            }
        }
        for (;;) {
            std::vector<std::size_t> late;
            ComputedStyle style = cascade_declared(target, element, parent, matched, rolls, rolled, late, rolled_back);
            if (late.empty())
                return style;
            cascade_rolled_back = true;
            for (std::size_t const at : late)
                rolled[at] = rolled_back_style(target, element, parent, matched[at].place, rolls[at], rolled_back);
        }
    }

    // A CSS-wide keyword as one declaration means it: which of inherit,
    // initial and unset, and the style inherit copies from — the parent's,
    // or what the declaration rolls back to.
    struct WideKeyword {
        Wide wide;
        ComputedStyle const* from;
    };

    ComputedStyle cascade_declared(std::size_t target, dom::Element const& element, ComputedStyle const& parent,
        std::vector<MatchedDeclaration> const& matched, std::vector<Rollback>& rolls,
        std::vector<ComputedStyle const*> const& rolled, std::vector<std::size_t>& late, RolledBack const& rolled_back)
    {
        ComputedStyle style = inherited_from(parent);
        // A modal dialog leaves its document inert, and is not itself
        // whatever it is in (HTML §6.3.1).
        if (dom::Element const* const blocking = element.document().blocking(); blocking && target == 0) {
            if (blocking == &element)
                style.inert = false;
            else if (element.parent() && element.parent()->type() == dom::NodeType::Document)
                style.inert = true;
        }
        inherited_weight = parent.font_weight;
        styling = &element;
        styling_pseudo = target != 0;
        // The element's language: its own declaration, else its parent's.
        if (std::optional<std::string_view> const declared = declared_language(element))
            style.language = *declared;
        // A border's initial width is medium (css-backgrounds-3 §3.3), and it
        // is kept as declared through the cascade whatever the style is then:
        // a width written while the style is none survives a style set later,
        // and a side that draws nothing is zeroed once the cascade is done.
        for (BorderSide* side : { &style.border_top, &style.border_right, &style.border_bottom, &style.border_left })
            side->width = 3;
        style.author_border = rolled_back.author_border;
        style.author_background = rolled_back.author_background;
        style.author_decorated = rolled_back.author_decorated;
        auto const keyword_at = [&](std::size_t at, Declaration const& declaration) -> std::optional<WideKeyword> {
            if (Rollback const kind = rollback_keyword(declaration.value); kind != Rollback::None) {
                if (rolls[at] == Rollback::None) {
                    rolls[at] = kind;
                    late.push_back(at);
                }
                if (rolled[at])
                    return WideKeyword { Wide::Inherit, rolled[at] };
                return WideKeyword { Wide::Unset, &parent };
            }
            std::vector<ComponentValue const*> const values = significant(declaration.value);
            if (std::optional<Wide> const wide = wide_keyword(values))
                return WideKeyword { *wide, &parent };
            // color: currentcolor is color: inherit (css-color-4 section 4.5): a
            // box's color cannot be its own value, whatever was declared
            // for it before.
            if (values.size() == 1 && values[0]->is_token(Token::Type::Ident)
                && ascii_ci_equals(values[0]->token().value, "currentcolor") && ascii_ci_equals(declaration.name, "color"))
                return WideKeyword { Wide::Inherit, &parent };
            return std::nullopt;
        };

        // Custom properties first: they cascade like any property and the
        // var() references in everything else read the settled set.
        // `initial` is the guaranteed-invalid value, hiding the inherited
        // one; `inherit` and `unset` keep the inherited.
        Registrations const* const registered = registrations_for(element.document());
        std::vector<std::pair<std::string const*, char>> registered_said; // a registered name and how its last declaration ended
        {
            std::vector<DeclaredCustom> declarations;
            for (std::size_t at = 0; at < matched.size(); ++at) {
                Declaration const& declaration = *matched[at].declaration;
                if (!declaration.name.starts_with("--"))
                    continue;
                DeclaredCustom declared;
                declared.name = &declaration.name;
                // (A sheet's declaration that settled before, referring to
                // nothing, is shared as it is.)
                bool const keepable = matched[at].of_sheet && rolls[at] == Rollback::None;
                if (keepable) {
                    if (auto const found = set.shared.settled_plain.find(&declaration); found != set.shared.settled_plain.end()) {
                        declared.ready = found->second;
                        declarations.push_back(std::move(declared));
                        continue;
                    }
                }
                declared.value = trimmed(declaration.value);
                if (keepable)
                    declared.kept_by = &declaration;
                if (rolls[at] != Rollback::None) {
                    // Rolled back: what the declarations left make of the
                    // name; with none left, unset.
                    if (ComputedStyle const* const from = rolled[at]) {
                        if (std::vector<ComponentValue> const* const value = from->custom ? from->custom->find(declaration.name) : nullptr) {
                            declared.value = *value;
                        } else {
                            declared.valid = false;
                            declared.value.clear();
                        }
                    } else {
                        declared.keeps_inherited = true;
                    }
                } else if (declared.value.size() == 1 && declared.value[0].is_token(Token::Type::Ident)) {
                    std::string_view const keyword = declared.value[0].token().value;
                    if (ascii_ci_equals(keyword, "initial")) {
                        declared.valid = false;
                        declared.value.clear();
                        declared.kept_by = nullptr;
                    } else if (ascii_ci_equals(keyword, "inherit") || ascii_ci_equals(keyword, "unset")) {
                        declared.keeps_inherited = true;
                        declared.kept_by = nullptr;
                    }
                }
                declarations.push_back(std::move(declared));
            }
            // One per name, the latest in cascade order, sorted by name.
            std::stable_sort(declarations.begin(), declarations.end(),
                [](DeclaredCustom const& a, DeclaredCustom const& b) { return *a.name < *b.name; });
            std::vector<DeclaredCustom> own;
            for (std::size_t i = 0; i < declarations.size(); ++i) {
                if (i + 1 < declarations.size() && *declarations[i + 1].name == *declarations[i].name)
                    continue;
                if (registered && registered->contains(*declarations[i].name)) {
                    char said = 'v';
                    if (!declarations[i].valid)
                        said = 'i';
                    else if (declarations[i].keeps_inherited)
                        said = ascii_ci_equals(declarations[i].value[0].token().value, "inherit") ? 'h' : 'u';
                    registered_said.emplace_back(declarations[i].name, said);
                }
                if (!declarations[i].keeps_inherited)
                    own.push_back(std::move(declarations[i]));
            }
            if (!own.empty())
                style.custom = settle_custom_properties(std::move(own), parent.custom, &set.shared);
        }
        // A declaration that reads custom properties is applied through its
        // substituted copy; one whose reference has no value and no fallback
        // is invalid at computed-value time and skipped.
        auto const with_vars = [&](Declaration const& declaration, auto&& use) {
            if (declaration.name.starts_with("--"))
                return;
            if (!contains_var(declaration.value)) {
                use(declaration);
                return;
            }
            Declaration copy;
            copy.name = declaration.name;
            copy.important = declaration.important;
            std::size_t budget = 65536;
            auto const lookup = [&](std::string_view name) -> std::vector<ComponentValue> const* {
                return style.custom ? style.custom->find(name) : nullptr;
            };
            if (substitute_vars(declaration.value, lookup, copy.value, 0, budget))
                use(copy);
        };

        // The font goes first: `em` and the font-relative units in the same
        // element's other declarations resolve against its size, and `ex` and
        // `ch` are measurements of the face itself, which the family, the
        // weight and the slant choose between. All four are settled here,
        // whatever order they were written in, and applied again with the
        // rest below, to the same values.
        parent_ratios = FontRatios(parent);
        outer_line = styled_line = parent.line_height;
        outer_line_font_size = styled_line_font_size = parent.font_size;
        bool font_pass_top = false;
        bool font_pass_right = false;
        bool font_pass_bottom = false;
        bool font_pass_left = false;
        for (std::size_t at = 0; at < matched.size(); ++at) {
            MatchedDeclaration const& entry = matched[at];
            if (entry.animated) {
                std::string_view const name = entry.animated->name;
                if (name == "font-size" || name == "font-family" || name == "font-weight" || name == "font-style"
                    || name == "font-stretch")
                    write_animated_property(style, *entry.animated, font_pass_top, font_pass_right, font_pass_bottom,
                        font_pass_left);
                continue;
            }
            with_vars(*entry.declaration, [&](Declaration const& declaration) {
                bool const is_font_size = ascii_ci_equals(declaration.name, "font-size");
                bool const is_font = ascii_ci_equals(declaration.name, "font");
                bool const is_all = ascii_ci_equals(declaration.name, "all");
                bool const is_face = ascii_ci_equals(declaration.name, "font-family")
                    || ascii_ci_equals(declaration.name, "font-weight")
                    || ascii_ci_equals(declaration.name, "font-style");
                if (is_font_size || is_font || is_all) {
                    // A CSS-wide keyword: the parent's size, or medium, or
                    // the size rolled back to.
                    if (std::optional<WideKeyword> const keyword = keyword_at(at, declaration)) {
                        style.font_size = keyword->wide == Wide::Initial ? initial_font_size : keyword->from->font_size;
                        return;
                    }
                }
                if (is_face) {
                    if (keyword_at(at, declaration))
                        return; // the keyword pass below settles it
                    apply(style, declaration, entry.base, font_pass_top, font_pass_right,
                        font_pass_bottom, font_pass_left);
                    return;
                }
                if (is_font_size) {
                    apply_font_size(style, parent, declaration);
                } else if (is_font) {
                    // The shorthand's size goes first too; its other parts follow in apply().
                    if (std::optional<FontShorthand> const parts
                        = split_font_shorthand(significant(declaration.value)); parts && leads_font_shorthand(*parts)) {
                        Declaration size_only;
                        size_only.name = "font-size";
                        size_only.value.push_back(*parts->size);
                        apply_font_size(style, parent, size_only);
                        // And the family it names, for the same reason.
                        if (!parts->family.empty()) {
                            Declaration family_only;
                            family_only.name = "font-family";
                            for (ComponentValue const* value : parts->family)
                                family_only.value.push_back(*value);
                            apply(style, family_only, entry.base, font_pass_top, font_pass_right,
                                font_pass_bottom, font_pass_left);
                        }
                    }
                }
            });
        }
        // No text smaller than the reader will have it (a size of nothing,
        // which hides text, stays nothing).
        if (float const least = set.media.preferences.minimum_font_size * set.media.device_scale;
            least > 0 && style.font_size > 0 && style.font_size < least)
            style.font_size = least;
        own_ratios = FontRatios(style);
        std::shared_ptr<CustomProperties const> const as_declared = style.custom;
        if (registered)
            settle_registered(style, parent, *registered, registered_said);
        // `color-scheme` before any color: a system color, and light-dark(),
        // in the element's other declarations are the used scheme's, whatever
        // order they were written in (css-color-adjust-1 §2). It is applied
        // again with the rest below, to the same value.
        for (std::size_t at = 0; at < matched.size(); ++at) {
            MatchedDeclaration const& entry = matched[at];
            if (entry.animated)
                continue;
            with_vars(*entry.declaration, [&](Declaration const& declaration) {
                bool const is_all = ascii_ci_equals(declaration.name, "all");
                if (!is_all && !ascii_ci_equals(declaration.name, "color-scheme"))
                    return;
                if (std::optional<WideKeyword> const keyword = keyword_at(at, declaration)) {
                    style.color_scheme = keyword->wide == Wide::Initial ? ComputedStyle::ColorScheme {} : keyword->from->color_scheme;
                    return;
                }
                if (is_all)
                    return;
                if (std::optional<ComputedStyle::ColorScheme> const scheme = parse_color_scheme(significant(declaration.value)))
                    style.color_scheme = *scheme;
            });
        }
        style.dark_scheme = uses_dark_scheme(style.color_scheme, element);
        DarkColors const colors_of_the_scheme(style.dark_scheme);
        // A registered color is the used scheme's as well: the values settled
        // above, before the scheme was known, took the light one's.
        if (registered && style.dark_scheme) {
            style.custom = as_declared;
            settle_registered(style, parent, *registered, registered_said);
        }
        // The initial color is CanvasText (css-color-4 §3): the root begins
        // with the one its scheme gives, and hands it down.
        if (target == 0 && style.dark_scheme && (!element.parent() || element.parent()->type() == dom::NodeType::Document))
            style.color = Color::rgb(255, 255, 255);
        // `direction` goes next, before anything that depends on it: a
        // flow-relative property is the physical one this element's own
        // direction names, so the direction has to be settled first
        // whatever order the declarations were written in. It is applied
        // again with the rest below, to the same value.
        for (std::size_t at = 0; at < matched.size(); ++at) {
            MatchedDeclaration const& entry = matched[at];
            if (entry.animated)
                continue;
            with_vars(*entry.declaration, [&](Declaration const& declaration) {
                bool const is_direction = ascii_ci_equals(declaration.name, "direction");
                // `writing-mode` settles with it, and for the same reason:
                // which physical edge a flow-relative name stands for is a
                // question about both.
                // And the line height, which a length in `lh` is taken of.
                bool const is_line = ascii_ci_equals(declaration.name, "line-height");
                if (is_line || ascii_ci_equals(declaration.name, "font")) {
                    if (std::optional<WideKeyword> const keyword = keyword_at(at, declaration))
                        style.line_height = keyword->wide == Wide::Initial ? LineHeight {} : keyword->from->line_height;
                    else
                        apply(style, declaration, entry.base, font_pass_top, font_pass_right, font_pass_bottom, font_pass_left);
                    return;
                }
                if (!is_direction && !ascii_ci_equals(declaration.name, "writing-mode"))
                    return;
                if (std::optional<WideKeyword> const keyword = keyword_at(at, declaration)) {
                    if (is_direction)
                        style.direction = keyword->wide == Wide::Initial ? Direction::Ltr : keyword->from->direction;
                    else
                        style.writing_mode
                            = keyword->wide == Wide::Initial ? WritingMode::HorizontalTb : keyword->from->writing_mode;
                    return;
                }
                bool unused_border_color = false;
                apply(style, declaration, entry.base, unused_border_color, unused_border_color,
                    unused_border_color, unused_border_color);
            });
        }
        styled_line = style.line_height;
        styled_line_font_size = style.font_size;
        // A text field whose border the page touched is drawn from its CSS:
        // what the page did not say is the built-in border, as every
        // engine's own sheet gives a field.
        bool const built_in_border = target == 0 && style.author_border && takes_text(element);
        if (built_in_border) {
            for (BorderSide* const side : { &style.border_top, &style.border_right, &style.border_bottom, &style.border_left }) {
                side->width = 1.0f * set.media.device_scale;
                side->style = BorderStyle::Solid;
                side->color = style.dark_scheme ? Color::rgb(195, 195, 195) : Color::rgb(0x76, 0x76, 0x76);
            }
        }
        bool border_top_color_set = built_in_border;
        bool border_right_color_set = built_in_border;
        bool border_bottom_color_set = built_in_border;
        bool border_left_color_set = built_in_border;
        for (std::size_t at = 0; at < matched.size(); ++at) {
            MatchedDeclaration const& entry = matched[at];
            if (entry.animated) {
                write_animated_property(style, *entry.animated, border_top_color_set, border_right_color_set,
                    border_bottom_color_set, border_left_color_set);
                continue;
            }
            declaration_context = entry.context;
            with_vars(*entry.declaration, [&](Declaration const& declaration) {
                if (std::optional<WideKeyword> const keyword = keyword_at(at, declaration)) {
                    // A flow-relative property inherits and resets the
                    // physical ones it stands for.
                    std::string const name = lowercase_name(declaration.name);
                    if (std::optional<LogicalMap> const logical
                        = logical_mapping(name, style.direction == Direction::Rtl, style.writing_mode)) {
                        for (std::string const& physical : logical->names)
                            apply_wide(style, *keyword->from, physical, keyword->wide, border_top_color_set,
                                border_right_color_set, border_bottom_color_set, border_left_color_set);
                        return;
                    }
                    apply_wide(style, *keyword->from, name, keyword->wide, border_top_color_set,
                        border_right_color_set, border_bottom_color_set, border_left_color_set);
                    return;
                }
                apply(style, declaration, entry.base, border_top_color_set, border_right_color_set,
                    border_bottom_color_set, border_left_color_set);
            });
        }
        declaration_context = 0;

        // The outline's currentColor is the element's color. Its width stays
        // as given with no style (CSS 2.1 §18.4: a child inherits it);
        // the painter draws nothing then.
        if (style.outline.current_color)
            style.outline.color = style.color;
        if (style.column_rule.current_color)
            style.column_rule.color = style.color;
        // currentColor is the border default.
        style.border_top.current_color = !border_top_color_set;
        style.border_right.current_color = !border_right_color_set;
        style.border_bottom.current_color = !border_bottom_color_set;
        style.border_left.current_color = !border_left_color_set;
        if (!border_top_color_set)
            style.border_top.color = style.color;
        if (!border_right_color_set)
            style.border_right.color = style.color;
        if (!border_bottom_color_set)
            style.border_bottom.color = style.color;
        if (!border_left_color_set)
            style.border_left.color = style.color;
        return style;
    }

    // What a box's cascaded style becomes once every declaration is in: the
    // values that follow from others of the box's own or from its parent's.
    void finish_cascade(ComputedStyle& style, std::size_t target, dom::Element const& element, ComputedStyle const& parent)
    {
        // A border that draws nothing has zero used width.
        for (BorderSide* side :
            { &style.border_top, &style.border_right, &style.border_bottom, &style.border_left }) {
            if (side->style == BorderStyle::None || side->style == BorderStyle::Hidden)
                side->width = 0;
        }
        settle_legacy_justify_items(style, parent);
        settle_overflow(style);
        // The legacy flexible box, now that its orientation and its clamp
        // are known (css-overflow-4 §6.1, as Firefox and Chrome lay it out):
        // vertical with a -webkit-line-clamp it is a block container whose
        // lines the clamp counts; otherwise a flex container along its
        // orientation. -webkit-line-clamp means nothing on any other box.
        if (style.webkit_box) {
            if (style.webkit_box_vertical && overflow_style_of(style).continues != OverflowStyle::Continue::Normal)
                style.display = style.display == Display::InlineFlex ? Display::InlineBlock : Display::FlowRoot;
            else
                style.flex_direction = style.webkit_box_vertical ? FlexDirection::Column : FlexDirection::Row;
        }
        // A text field the page gave a border of its own and no background
        // has lost its built-in face, and shows the field's own white as a
        // background (HTML's `background-color: Field`): under the border
        // and within its corners, as any background is.
        if (target == 0 && style.author_border && !style.author_background && takes_text(element))
            style.background_color = style.dark_scheme ? Color::rgb(59, 59, 59) : Color::rgb(255, 255, 255);
        // css-text-3 §7.1: `match-parent` computes to the parent's own
        // alignment, with `start` and `end` resolved against the PARENT's
        // direction — which is the whole point of it, since inheriting the
        // keyword would resolve it against this box's direction instead.
        // The parent's value is already settled, so it is never the keyword.
        auto const parent_side = [&](bool ending) {
            bool const rtl = parent.direction == Direction::Rtl;
            return rtl == ending ? TextAlign::Left : TextAlign::Right;
        };
        // On the root there is no parent to match, and the keyword computes
        // to `start` — which the root's own direction then resolves.
        bool const root = !element.parent() || element.parent()->type() == dom::NodeType::Document;
        if (root) {
            if (style.text_align == TextAlign::MatchParent)
                style.text_align = TextAlign::Start;
            if (style.text_align_last == TextAlignLast::MatchParent)
                style.text_align_last = TextAlignLast::Start;
        }
        if (style.text_align == TextAlign::MatchParent) {
            style.text_align = parent.text_align;
            if (style.text_align == TextAlign::Start)
                style.text_align = parent_side(false);
            else if (style.text_align == TextAlign::End)
                style.text_align = parent_side(true);
        }
        if (style.text_align_last == TextAlignLast::MatchParent) {
            switch (parent.text_align_last) {
            case TextAlignLast::Start:
                style.text_align_last = parent_side(false) == TextAlign::Left ? TextAlignLast::Left
                                                                              : TextAlignLast::Right;
                break;
            case TextAlignLast::End:
                style.text_align_last = parent_side(true) == TextAlign::Left ? TextAlignLast::Left
                                                                            : TextAlignLast::Right;
                break;
            case TextAlignLast::MatchParent: // settled already; cannot happen
                style.text_align_last = TextAlignLast::Auto;
                break;
            default:
                style.text_align_last = parent.text_align_last;
                break;
            }
        }
        // display: contents (CSS Display 3 §2.5, §2.8, Appendix B) computes
        // to block on the root, and to none on an element whose rendering
        // is not all CSS boxes: taking away its box and keeping its
        // children would be no rendering at all.
        if (target == 0 && style.display == Display::Contents) {
            if (root)
                style.display = Display::Block;
            else if (!unboxes(element))
                style.display = Display::None;
        }
        // css-display-3 §2.7: the root element's box is blockified, as an
        // absolutely positioned one's is below. So is a legend's, in every
        // style it has (HTML §15.3.13).
        if (target == 0 && (root || element.is_html("legend"))) {
            switch (style.display) {
            case Display::Inline:
            case Display::InlineBlock:
                style.display = Display::Block;
                break;
            case Display::InlineFlex:
                style.display = Display::Flex;
                break;
            case Display::InlineGrid:
                style.display = Display::Grid;
                break;
            case Display::InlineTable:
                style.display = Display::Table;
                break;
            default:
                break;
            }
        }
        // css-writing-modes-4 §3.1: an inline box whose writing mode is not
        // its parent's starts a flow of its own, as an inline-block.
        if (target == 0 && !root && style.display == Display::Inline && style.writing_mode != parent.writing_mode)
            style.display = Display::InlineBlock;
        // css-position-4 §3.1: in the top layer a box is absolutely positioned
        // whatever it says, and so is the box behind it.
        if ((target == 0 || target == 9) && element.in_top_layer() && !style.out_of_flow())
            style.position = Position::Absolute;
        // CSS 2.1 §9.7: an absolutely positioned box does not float, and
        // an inline-level one becomes the block-level kind of itself; its
        // static position stays where the inline box would have begun.
        if (style.out_of_flow()) {
            style.floating = Float::None;
            switch (style.display) {
            case Display::Inline:
            case Display::InlineBlock:
                style.display = Display::Block;
                style.blockified = true;
                break;
            case Display::InlineFlex:
                style.display = Display::Flex;
                style.blockified = true;
                break;
            case Display::InlineGrid:
                style.display = Display::Grid;
                style.blockified = true;
                break;
            case Display::InlineTable:
                style.display = Display::Table;
                style.blockified = true;
                break;
            case Display::TableRowGroup:
            case Display::TableHeaderGroup:
            case Display::TableFooterGroup:
            case Display::TableRow:
            case Display::TableCell:
            case Display::TableCaption:
            case Display::TableColumnGroup:
            case Display::TableColumn:
                style.display = Display::Block;
                break;
            default:
                break;
            }
        }
        // css-ruby-1 §2.1: a part of a ruby that is blockified is a block and
        // no part of one; a ruby is a block ruby.
        if (style.ruby_role != RubyRole::None && style.ruby_role != RubyRole::Ruby
            && (style.display != Display::Inline || style.floating != Float::None)) {
            style.ruby_role = RubyRole::None;
            if (style.display == Display::Inline)
                style.display = Display::Block;
        }
        // Overflow applies not to rows, groups and columns; a cell and a
        // caption are block containers, and clip and scroll as one
        // (css-overflow-3 §3). What is out of the flow is no part of a table.
        style.overflow_applies = !is_table_internal(style.display) || style.display == Display::TableCell
            || style.display == Display::TableCaption || style.floating != Float::None;
        // Where decorations an inline box declares are drawn: at the line's
        // baseline unless it or an inline box around it is moved off it.
        style.raised_inline = style.display == Display::Inline
            && (!style.vertical_align.on_baseline()
                || (parent.display == Display::Inline && parent.raised_inline));
        // css-text-decor-4 §2.1: decorations reach in-flow children alone,
        // and never the inside of an atomic inline: a float, an absolutely
        // positioned box, a ruby annotation and an inline-block start with none of their
        // ancestors' (their own still decorate their text).
        if (style.out_of_flow() || style.floating != Float::None || style.display == Display::InlineBlock
            || style.display == Display::InlineFlex || style.display == Display::InlineGrid
            || style.display == Display::InlineTable || style.ruby_role == RubyRole::Text || style.ruby_role == RubyRole::TextContainer)
            style.decorations = nullptr;
        // What ends a box's CSS animations and transitions: display: none on
        // it or on anything it is in.
        style.undisplayed = parent.undisplayed || style.display == Display::None;
        // user-select's used value (css-ui-4 §6.1): auto is none on a
        // generated box, contain in an editable element, and otherwise the
        // parent's when that is all or none, else text.
        if (style.user_select != UserSelect::Auto) {
            style.user_select_used = style.user_select;
        } else if (target != 0) {
            style.user_select_used = UserSelect::None;
        } else {
            dom::Attr const* const editable = element.find_attribute("contenteditable");
            bool const editing = element.is_html("input") || element.is_html("textarea")
                || (editable && !ascii_ci_equals(editable->value, "false"));
            if (editing)
                style.user_select_used = UserSelect::Contain;
            else if (parent.user_select_used == UserSelect::All || parent.user_select_used == UserSelect::None)
                style.user_select_used = parent.user_select_used;
            else
                style.user_select_used = UserSelect::Text;
        }
    }

    void apply_font_size(ComputedStyle& style, ComputedStyle const& parent,
        Declaration const& declaration)
    {
        auto const values = significant(declaration.value);
        if (values.size() != 1)
            return;
        ComponentValue const& value = *values[0];
        if (value.is_token(Token::Type::Ident)) {
            std::string_view const name = value.token().value;
            struct Keyword {
                std::string_view name;
                float factor;
            };
            constexpr Keyword keywords[] = {
                { "xx-small", 3.0f / 5.0f },
                { "x-small", 3.0f / 4.0f },
                { "small", 8.0f / 9.0f },
                { "medium", 1.0f },
                { "large", 6.0f / 5.0f },
                { "x-large", 3.0f / 2.0f },
                { "xx-large", 2.0f },
            };
            for (Keyword const& keyword : keywords) {
                if (ascii_ci_equals(name, keyword.name)) {
                    style.font_size = initial_font_size * keyword.factor;
                    return;
                }
            }
            if (ascii_ci_equals(name, "larger"))
                style.font_size = parent.font_size * 1.2f;
            else if (ascii_ci_equals(name, "smaller"))
                style.font_size = parent.font_size / 1.2f;
            return;
        }
        // em/% on font-size resolve against the parent's font-size.
        LengthContext const context = length_context(parent, parent_ratios);
        auto length = parse_length_percent(value, context, false);
        if (!length)
            return;
        if (length->kind == LengthPercent::Kind::Px)
            style.font_size = length->value;
        else if (length->kind == LengthPercent::Kind::Percent)
            style.font_size = parent.font_size * length->value / 100.0f;
        else if (length->kind == LengthPercent::Kind::Calc)
            style.font_size = std::max(0.0f, length->value + parent.font_size * length->percent / 100.0f);
        else if (length->kind == LengthPercent::Kind::Math)
            style.font_size = std::max(0.0f, resolve_expression(length->expression, parent.font_size));
    }

    // border-image and its five longhands (css-backgrounds-3 §6).
    static void apply_border_image(ComputedStyle& style, std::string const& name, std::vector<ComponentValue const*> const& values,
        LengthContext const& context, net::Url const* base)
    {
        using Measure = BorderImage::Measure;
        BorderImage whole = style.border_image && name != "border-image" ? *style.border_image : BorderImage {};
        // One to four values for the four sides, as margin's.
        auto const shared_out = [](std::vector<Measure> const& given) {
            std::array<Measure, 4> sides;
            sides[0] = given[0];
            sides[1] = given.size() > 1 ? given[1] : given[0];
            sides[2] = given.size() > 2 ? given[2] : given[0];
            sides[3] = given.size() > 3 ? given[3] : sides[1];
            return sides;
        };
        auto const number = [](ComponentValue const& value) -> std::optional<Measure> {
            if (!value.is_token(Token::Type::Number) || value.token().numeric_value < 0)
                return std::nullopt;
            return Measure { Measure::Kind::Number, static_cast<float>(value.token().numeric_value), {} };
        };
        auto const length = [&](ComponentValue const& value) -> std::optional<Measure> {
            std::optional<LengthPercent> const parsed = parse_length_percent(value, context, false);
            if (!parsed || parsed->value < 0)
                return std::nullopt;
            return Measure { Measure::Kind::Length, 0, *parsed };
        };
        auto const slice = [&](Values const& given) {
            std::vector<Measure> sides;
            bool fill = false;
            for (ComponentValue const* value : given) {
                // Before the sides or after them, not among them.
                if (is_ident(value, "fill") && !fill && (value == given.front() || value == given.back())) {
                    fill = true;
                    continue;
                }
                std::optional<Measure> side = number(*value);
                if (!side && value->is_token(Token::Type::Percentage))
                    side = length(*value);
                // A calculation that comes to a percentage, held at nothing.
                if (!side && value->is_function() && is_math_function(value->function().name)) {
                    std::optional<LengthPercent> const share = parse_length_percent(*value, context, false);
                    if (share && share->kind == LengthPercent::Kind::Percent)
                        side = Measure { Measure::Kind::Length, 0, LengthPercent::percent_of(std::max(0.0f, share->value)) };
                }
                if (!side)
                    return false;
                sides.push_back(*side);
            }
            if (sides.empty() || sides.size() > 4)
                return false;
            whole.slice = shared_out(sides);
            whole.fill = fill;
            return true;
        };
        auto const measured = [&](Values const& given, bool outset) {
            std::vector<Measure> sides;
            for (ComponentValue const* value : given) {
                std::optional<Measure> side = number(*value);
                if (!side)
                    side = length(*value);
                if (!side && !outset && is_ident(value, "auto"))
                    side = Measure { Measure::Kind::Auto, 0, {} };
                if (!side || (outset && side->length.has_percent()))
                    return false;
                sides.push_back(*side);
            }
            if (sides.empty() || sides.size() > 4)
                return false;
            (outset ? whole.outset : whole.width) = shared_out(sides);
            return true;
        };
        auto const repeat = [&](Values const& given) {
            std::vector<BorderImage::Repeat> ways;
            for (ComponentValue const* value : given) {
                if (is_ident(value, "stretch"))
                    ways.push_back(BorderImage::Repeat::Stretch);
                else if (is_ident(value, "repeat"))
                    ways.push_back(BorderImage::Repeat::Repeat);
                else if (is_ident(value, "round"))
                    ways.push_back(BorderImage::Repeat::Round);
                else if (is_ident(value, "space"))
                    ways.push_back(BorderImage::Repeat::Space);
                else
                    return false;
            }
            if (ways.empty() || ways.size() > 2)
                return false;
            whole.repeat_x = ways[0];
            whole.repeat_y = ways.back();
            return true;
        };
        auto const source = [&](ComponentValue const& value) {
            std::optional<BackgroundImage> image = parse_background_image(value, context, style.color, base);
            if (!image)
                return false;
            whole.source = std::move(*image);
            return true;
        };
        bool taken = false;
        if (name == "border-image-source") {
            taken = values.size() == 1 && source(*values[0]);
        } else if (name == "border-image-slice") {
            taken = slice(values);
        } else if (name == "border-image-width") {
            taken = measured(values, false);
        } else if (name == "border-image-outset") {
            taken = measured(values, true);
        } else if (name == "border-image-repeat") {
            taken = repeat(values);
        } else if (name == "border-image") {
            // <source> || <slice> [ / <width>? [ / <outset> ]? ]? || <repeat>
            Values parts[3];
            Values ways;
            std::size_t part = 0;
            bool sliced = false;
            bool closed = false; // something else came after the measures
            bool pictured = false;
            for (ComponentValue const* value : values) {
                if (value->is_token(Token::Type::Delim) && value->token().delim == U'/') {
                    if (!sliced || closed || ++part > 2)
                        return;
                    continue;
                }
                bool const measure = value->is_token(Token::Type::Number) || value->is_token(Token::Type::Percentage)
                    || value->is_token(Token::Type::Dimension) || is_ident(value, "fill") || is_ident(value, "auto")
                    || (value->is_function() && is_math_function(value->function().name));
                if (measure) {
                    if (closed)
                        return;
                    sliced = true;
                    parts[part].push_back(value);
                    continue;
                }
                closed = closed || sliced;
                if (is_ident(value, "stretch") || is_ident(value, "repeat") || is_ident(value, "round") || is_ident(value, "space")) {
                    ways.push_back(value);
                } else {
                    if (pictured || !source(*value))
                        return;
                    pictured = true;
                }
            }
            if ((part == 1 && parts[1].empty()) || (part == 2 && parts[2].empty()))
                return;
            taken = (!sliced || slice(parts[0])) && (parts[1].empty() || measured(parts[1], false))
                && (parts[2].empty() || measured(parts[2], true)) && (ways.empty() || repeat(ways));
        }
        if (taken)
            style.border_image = std::make_shared<BorderImage const>(std::move(whole));
    }

    void apply(ComputedStyle& style, Declaration const& declaration, net::Url const* base,
        bool& border_top_color_set, bool& border_right_color_set, bool& border_bottom_color_set,
        bool& border_left_color_set)
    {
        std::string const name = [&] {
            std::string lowered;
            for (char const c : declaration.name)
                lowered += static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
            return lowered;
        }();
        // A vendor-prefixed alias is read as its standard property, in its
        // place in cascade order: whichever of the two comes later wins.
        if (std::optional<std::string_view> const standard = property_alias_of(name)) {
            Declaration renamed = declaration;
            renamed.name = std::string(*standard);
            apply(style, renamed, base, border_top_color_set, border_right_color_set, border_bottom_color_set,
                border_left_color_set);
            return;
        }
        auto const values = significant(declaration.value);
        if (values.empty())
            return;
        // A math function that comes to a number is read as the number, so
        // every property that takes one takes calc(1 - .3).
        if (!name.starts_with("--") && std::any_of(values.begin(), values.end(), [](ComponentValue const* value) { return value->is_function(); })) {
            Declaration settled = declaration;
            LengthContext const lengths = length_context(style, own_ratios);
            bool const tokens = settle_token_functions(settled.value, lengths, [this](bool count) { return sibling_place(count); });
            if (settle_numbers(settled.value, lengths) || tokens) {
                apply(style, settled, base, border_top_color_set, border_right_color_set, border_bottom_color_set,
                    border_left_color_set);
                return;
            }
        }
        // A flow-relative property is the physical one it names for this
        // element's direction, written here on the way in so that nothing
        // below the cascade has to know the difference. Doing it in
        // cascade order is what lets a `margin-left` written afterwards
        // win, and `direction` is already settled by its own pass.
        if (std::optional<LogicalMap> const logical
            = logical_mapping(name, style.direction == Direction::Rtl, style.writing_mode)) {
            // A shorthand that shares its values out takes one per edge and
            // no more; anything longer is not a value it can have.
            if (logical->split && logical->names.size() > 1 && values.size() > logical->names.size())
                return;
            for (std::size_t i = 0; i < logical->names.size(); ++i) {
                Declaration physical;
                physical.name = logical->names[i];
                physical.important = declaration.important;
                if (!logical->split || logical->names.size() == 1 || values.size() < 2) {
                    for (ComponentValue const* const value : values)
                        physical.value.push_back(*value);
                } else {
                    physical.value.push_back(*values[i]);
                }
                apply(style, physical, base, border_top_color_set, border_right_color_set,
                    border_bottom_color_set, border_left_color_set);
            }
            return;
        }
        LengthContext const context = length_context(style, own_ratios);
        // The anchor functions, where the property takes them.
        struct AnchorFunctions {
            unsigned before = t_anchor_functions;
            AnchorTree tree_before = t_anchor_tree;
            explicit AnchorFunctions(std::string const& property)
            {
                bool const inset = property == "top" || property == "right" || property == "bottom" || property == "left" || property == "inset";
                bool const sized = property == "width" || property == "height" || property.starts_with("min-") || property.starts_with("max-")
                    || property.starts_with("margin");
                // Bit 4: a height, where a percentage that comes to 0% still
                // makes the height auto when what it is of is indefinite.
                // (Not min-height: its percentage of an indefinite height is 0, and the rest of the sum stands.)
                bool const height = property == "height" || property == "max-height";
                t_anchor_functions = (inset ? 3u : 0u) | (sized ? 2u : 0u) | (height ? 4u : 0u);
            }
            ~AnchorFunctions()
            {
                t_anchor_functions = before;
                t_anchor_tree = tree_before;
            }
        } const anchor_functions(name);
        t_anchor_tree = { [](void const* of) { return static_cast<std::remove_cvref_t<decltype(*this)> const*>(of)->declaration_tree(); }, this };

        auto const one_length = [&](LengthPercent& out, bool allow_auto) {
            if (values.size() != 1)
                return;
            if (auto length = parse_length_percent(*values[0], context, allow_auto))
                out = *length;
        };
        auto const one_color = [&](Color& out) {
            if (values.size() != 1)
                return false;
            if (auto color = parse_color_component(*values[0], style.color)) {
                out = *color;
                return true;
            }
            return false;
        };
        auto const four_lengths = [&](LengthPercent& top, LengthPercent& right,
                                      LengthPercent& bottom, LengthPercent& left, bool allow_auto) {
            std::vector<LengthPercent> sides;
            for (ComponentValue const* value : values) {
                auto length = parse_length_percent(*value, context, allow_auto);
                if (!length)
                    return;
                sides.push_back(*length);
            }
            if (sides.empty() || sides.size() > 4)
                return;
            top = sides[0];
            right = sides.size() > 1 ? sides[1] : sides[0];
            bottom = sides.size() > 2 ? sides[2] : sides[0];
            left = sides.size() > 3 ? sides[3] : right;
        };

        if (name == "content") {
            // normal | none | [ <string> | attr(<name>) | open-quote | close-quote
            // | no-open-quote | no-close-quote ]+ — anything else in the list
            // (url(), counters: not written yet) leaves the declaration unapplied.
            if (values.size() == 1 && is_ident(values[0], "normal")) {
                style.content = Content {};
                return;
            }
            if (values.size() == 1 && is_ident(values[0], "none")) {
                style.content = Content {};
                style.content.kind = Content::Kind::None;
                return;
            }
            Content content;
            content.kind = Content::Kind::Items;
            // What follows a slash is the content's alternative text
            // (css-content-3 §1.2): strings, attr() and counters only.
            std::vector<ContentItem>* into = &content.items;
            for (ComponentValue const* value : values) {
                if (value->is_token(Token::Type::Delim) && value->token().delim == '/') {
                    if (content.alt || content.items.empty())
                        return;
                    content.alt.emplace();
                    into = &*content.alt;
                    continue;
                }
                ContentItem item;
                if (value->is_token(Token::Type::String)) {
                    item.text = value->token().value;
                } else if (value->is_function() && ascii_ci_equals(value->function().name, "attr")) {
                    // attr(<name>) or attr(<name>, <fallback>): the fallback
                    // stands in for an absent attribute — a string as
                    // itself, anything else as the empty string.
                    auto const arguments = significant(value->function().values);
                    if (arguments.empty() || !arguments[0]->is_token(Token::Type::Ident))
                        return;
                    if (arguments.size() > 1) {
                        if (!arguments[1]->is_token(Token::Type::Comma) || arguments.size() > 3)
                            return;
                        if (arguments.size() == 3 && arguments[2]->is_token(Token::Type::String))
                            item.fallback = arguments[2]->token().value;
                    }
                    item.kind = ContentItem::Kind::Attr;
                    item.text = RuleSet::lowercased(arguments[0]->token().value);
                } else if (value->is_function()
                    && (ascii_ci_equals(value->function().name, "counter")
                        || ascii_ci_equals(value->function().name, "counters"))) {
                    // counter(<name> [, <counter-style>]?) and
                    // counters(<name>, <string> [, <counter-style>]?): the
                    // separator is what goes between the nested values, so
                    // only the plural form takes one and it is not optional.
                    bool const nested = ascii_ci_equals(value->function().name, "counters");
                    auto const arguments = significant(value->function().values);
                    std::size_t const wanted = nested ? 3 : 1;
                    if (arguments.size() != wanted && arguments.size() != wanted + 2)
                        return;
                    if (!arguments[0]->is_token(Token::Type::Ident))
                        return;
                    if (nested) {
                        if (!arguments[1]->is_token(Token::Type::Comma)
                            || !arguments[2]->is_token(Token::Type::String))
                            return;
                        item.fallback = arguments[2]->token().value;
                    }
                    if (arguments.size() == wanted + 2) {
                        if (!arguments[wanted]->is_token(Token::Type::Comma))
                            return;
                        auto const type = read_counter_style(arguments[wanted + 1], false);
                        if (!type)
                            return;
                        item.style = *type;
                    }
                    item.kind = nested ? ContentItem::Kind::Counters : ContentItem::Kind::Counter;
                    item.text = arguments[0]->token().value; // counter names are case-sensitive
                } else if (is_ident(value, "open-quote")) {
                    item.kind = ContentItem::Kind::OpenQuote;
                } else if (is_ident(value, "close-quote")) {
                    item.kind = ContentItem::Kind::CloseQuote;
                } else if (is_ident(value, "no-open-quote")) {
                    item.kind = ContentItem::Kind::NoOpenQuote;
                } else if (is_ident(value, "no-close-quote")) {
                    item.kind = ContentItem::Kind::NoCloseQuote;
                } else {
                    return;
                }
                if (into != &content.items && item.kind != ContentItem::Kind::String && item.kind != ContentItem::Kind::Attr
                    && item.kind != ContentItem::Kind::Counter && item.kind != ContentItem::Kind::Counters)
                    return;
                into->push_back(std::move(item));
            }
            style.content = std::move(content);
            return;
        }
        if (name == "counter-reset" || name == "counter-increment" || name == "counter-set") {
            // none | [ <custom-ident> <integer>? ]+ — the integer left out
            // means one for counter-increment and nothing for the other two.
            // A name the list cannot hold (none, or a CSS-wide keyword, which
            // never reaches here) drops the whole declaration, as does a
            // stray value: the property is all-or-nothing.
            auto const list = std::make_shared<CounterOps>();
            if (!(values.size() == 1 && is_ident(values[0], "none"))) {
                int const written = name == "counter-increment" ? 1 : 0;
                for (std::size_t i = 0; i < values.size(); ++i) {
                    if (!values[i]->is_token(Token::Type::Ident))
                        return;
                    std::string const& counter = values[i]->token().value;
                    if (ascii_ci_equals(counter, "none") || ascii_ci_equals(counter, "inherit")
                        || ascii_ci_equals(counter, "initial") || ascii_ci_equals(counter, "unset")
                        || ascii_ci_equals(counter, "revert") || ascii_ci_equals(counter, "default"))
                        return;
                    CounterValue value = written;
                    if (i + 1 < values.size() && values[i + 1]->is_token(Token::Type::Number)) {
                        auto const integer = parse_counter_integer(values[i + 1]);
                        if (!integer)
                            return;
                        value = *integer;
                        ++i;
                    }
                    list->push_back(CounterOp { counter, value });
                }
                if (list->empty())
                    return;
            }
            if (name == "counter-reset")
                style.counter_reset = list;
            else if (name == "counter-increment")
                style.counter_increment = list;
            else
                style.counter_set = list;
            return;
        }
        if (name == "quotes") {
            // none | auto | [ <open-string> <close-string> ]+
            if (values.size() == 1 && is_ident(values[0], "none")) {
                style.quotes = std::make_shared<QuotePairs const>();
                return;
            }
            if (values.size() == 1 && is_ident(values[0], "auto")) {
                style.quotes = nullptr;
                return;
            }
            if (values.size() % 2 != 0)
                return;
            QuotePairs pairs;
            for (std::size_t i = 0; i + 1 < values.size(); i += 2) {
                if (!values[i]->is_token(Token::Type::String) || !values[i + 1]->is_token(Token::Type::String))
                    return;
                pairs.emplace_back(values[i]->token().value, values[i + 1]->token().value);
            }
            style.quotes = std::make_shared<QuotePairs const>(std::move(pairs));
            return;
        }
        if (name == "display") {
            // One keyword, or the two-value form: an outer type (block or
            // inline) with an inner one (flow, flow-root, flex, grid, table).
            if (values.empty() || values.size() > 2)
                return;
            for (ComponentValue const* value : values) {
                if (!value->is_token(Token::Type::Ident))
                    return;
            }
            std::string_view keyword = values[0]->token().value;
            if (values.size() == 2) {
                std::string_view outer = values[0]->token().value;
                std::string_view inner = values[1]->token().value;
                // Either order is allowed.
                if (ascii_ci_equals(inner, "block") || ascii_ci_equals(inner, "inline"))
                    std::swap(outer, inner);
                bool const inline_outer = ascii_ci_equals(outer, "inline");
                if (!inline_outer && !ascii_ci_equals(outer, "block"))
                    return;
                if (ascii_ci_equals(inner, "flow"))
                    keyword = inline_outer ? "inline" : "block";
                else if (ascii_ci_equals(inner, "flow-root"))
                    keyword = inline_outer ? "inline-block" : "flow-root";
                else if (ascii_ci_equals(inner, "flex"))
                    keyword = inline_outer ? "inline-flex" : "flex";
                else if (ascii_ci_equals(inner, "grid"))
                    keyword = inline_outer ? "inline-grid" : "grid";
                else if (ascii_ci_equals(inner, "grid-lanes"))
                    keyword = inline_outer ? "inline-grid-lanes" : "grid-lanes";
                else if (ascii_ci_equals(inner, "table"))
                    keyword = inline_outer ? "inline-table" : "table";
                // css-display-3 §2.2: math computes to flow on anything but a
                // MathML element, and no box here lays MathML out as math.
                else if (ascii_ci_equals(inner, "ruby")) {
                    style.display = inline_outer ? Display::Inline : Display::Block;
                    style.ruby_role = RubyRole::Ruby;
                    style.webkit_box = false;
                    style.grid_lanes = false;
                    return;
                }
                else if (ascii_ci_equals(inner, "math"))
                    keyword = inline_outer ? "inline" : "block";
                else
                    return;
            } else if (ascii_ci_equals(keyword, "math")) {
                keyword = "inline"; // `math` alone is `inline math`
            } else if (ascii_ci_equals(keyword, "flow")) {
                keyword = "block"; // and `flow` alone is `block flow`
            }
            // The parts of a ruby (css-ruby-1 §2.1): `ruby` alone or with its
            // outer type, the others by themselves.
            {
                static constexpr std::pair<std::string_view, RubyRole> parts[] = { { "ruby", RubyRole::Ruby }, { "ruby-base", RubyRole::Base },
                    { "ruby-text", RubyRole::Text }, { "ruby-base-container", RubyRole::BaseContainer },
                    { "ruby-text-container", RubyRole::TextContainer } };
                for (auto const& [word, role] : parts) {
                    if (!ascii_ci_equals(keyword, word))
                        continue;
                    style.display = Display::Inline;
                    style.ruby_role = role;
                    style.webkit_box = false;
                    style.grid_lanes = false;
                    return;
                }
            }
            if (values.size() == 1 && ascii_ci_equals(keyword, "-webkit-flex"))
                keyword = "flex";
            else if (values.size() == 1 && ascii_ci_equals(keyword, "-webkit-inline-flex"))
                keyword = "inline-flex";
            // The legacy flexible box (css-overflow-4 §6.1): a flex container
            // now, settled once the cascade knows its orientation and clamp.
            if (values.size() == 1
                && (ascii_ci_equals(keyword, "-webkit-box") || ascii_ci_equals(keyword, "-webkit-inline-box"))) {
                style.display = ascii_ci_equals(keyword, "-webkit-box") ? Display::Flex : Display::InlineFlex;
                style.ruby_role = RubyRole::None;
                style.webkit_box = true;
                return;
            }
            for (std::string_view const known : { "none", "contents", "inline", "list-item", "flow-root", "flex",
                     "inline-flex", "block", "grid", "inline-grid", "table", "inline-table", "inline-block",
                     "table-cell", "table-caption", "table-column", "table-column-group", "table-row-group",
                     "table-header-group", "table-footer-group", "table-row", "grid-lanes", "inline-grid-lanes" }) {
                if (ascii_ci_equals(keyword, known)) {
                    style.webkit_box = false;
                    style.grid_lanes = false;
                    style.ruby_role = RubyRole::None;
                }
            }
            if (ascii_ci_equals(keyword, "none"))
                style.display = Display::None;
            else if (values.size() == 1 && ascii_ci_equals(keyword, "contents"))
                style.display = Display::Contents;
            else if (ascii_ci_equals(keyword, "inline"))
                style.display = Display::Inline;
            else if (ascii_ci_equals(keyword, "list-item"))
                style.display = Display::ListItem;
            else if (ascii_ci_equals(keyword, "flow-root"))
                style.display = Display::FlowRoot;
            else if (ascii_ci_equals(keyword, "flex"))
                style.display = Display::Flex;
            else if (ascii_ci_equals(keyword, "inline-flex"))
                style.display = Display::InlineFlex;
            else if (ascii_ci_equals(keyword, "block"))
                style.display = Display::Block;
            else if (ascii_ci_equals(keyword, "grid"))
                // A grid container lays out as a block until grid lands, but
                // as a formatting context root whose items are roots too:
                // no margin passes through it or them, as the real thing has it.
                style.display = Display::Grid;
            else if (ascii_ci_equals(keyword, "inline-grid"))
                style.display = Display::InlineGrid;
            else if (ascii_ci_equals(keyword, "grid-lanes") || ascii_ci_equals(keyword, "inline-grid-lanes")) {
                // A grid container whose items stack in lanes (css-grid-3 §2.2).
                style.display = ascii_ci_equals(keyword, "grid-lanes") ? Display::Grid : Display::InlineGrid;
                style.grid_lanes = true;
            }
            else if (ascii_ci_equals(keyword, "table"))
                style.display = Display::Table;
            else if (ascii_ci_equals(keyword, "inline-table"))
                style.display = Display::InlineTable;
            else if (ascii_ci_equals(keyword, "inline-block"))
                style.display = Display::InlineBlock;
            else if (ascii_ci_equals(keyword, "table-cell"))
                style.display = Display::TableCell;
            else if (ascii_ci_equals(keyword, "table-caption"))
                style.display = Display::TableCaption;
            else if (ascii_ci_equals(keyword, "table-column"))
                style.display = Display::TableColumn;
            else if (ascii_ci_equals(keyword, "table-column-group"))
                style.display = Display::TableColumnGroup;
            else if (ascii_ci_equals(keyword, "table-row-group"))
                style.display = Display::TableRowGroup;
            else if (ascii_ci_equals(keyword, "table-header-group"))
                style.display = Display::TableHeaderGroup;
            else if (ascii_ci_equals(keyword, "table-footer-group"))
                style.display = Display::TableFooterGroup;
            else if (ascii_ci_equals(keyword, "table-row"))
                style.display = Display::TableRow;
            return;
        }
        if (name == "transform" || name == "-webkit-transform") {
            // none | <transform-function>+
            if (values.size() == 1 && is_ident(values[0], "none")) {
                edit_transforms(style, [](Transforms& t) { t.list = nullptr; });
                return;
            }
            std::optional<TransformList> list = parse_transform_list(values, context);
            if (!list)
                return;
            edit_transforms(style, [&](Transforms& t) { t.list = std::make_shared<TransformList const>(std::move(*list)); });
            return;
        }
        if (name == "translate") {
            // none | <length-percentage> [ <length-percentage> <length>? ]?
            if (values.size() == 1 && is_ident(values[0], "none")) {
                edit_transforms(style, [](Transforms& t) { t.translate.reset(); });
                return;
            }
            if (values.empty() || values.size() > 3)
                return;
            TranslateValue moved;
            std::optional<LengthPercent> const x = parse_length_percent(*values[0], context, false);
            if (!x)
                return;
            moved.x = transform_length(*x);
            if (values.size() > 1) {
                std::optional<LengthPercent> const y = parse_length_percent(*values[1], context, false);
                if (!y)
                    return;
                moved.y = transform_length(*y);
            }
            if (values.size() > 2) {
                std::optional<LengthPercent> const z = parse_length_percent(*values[2], context, false, false);
                if (!z)
                    return;
                moved.z = static_cast<double>(z->value);
            }
            edit_transforms(style, [&](Transforms& t) { t.translate = moved; });
            return;
        }
        if (name == "rotate") {
            // none | <angle> | [ x | y | z | <number>{3} ] && <angle>
            if (values.size() == 1 && is_ident(values[0], "none")) {
                edit_transforms(style, [](Transforms& t) { t.rotate.reset(); });
                return;
            }
            RotateValue turned;
            std::optional<double> angle;
            std::vector<double> axis;
            bool named = false;
            bool axis_ended = false; // something has come after the numbers
            for (ComponentValue const* value : values) {
                bool const is_axis_number = value->is_token(Token::Type::Number)
                    && (!axis.empty() || value->token().numeric_value != 0 || values.size() > 1);
                if (!axis.empty() && !is_axis_number)
                    axis_ended = true;
                if (value->is_token(Token::Type::Ident)) {
                    std::string_view const word = value->token().value;
                    if (named || !axis.empty())
                        return;
                    named = true;
                    if (ascii_ci_equals(word, "x"))
                        turned = { 1, 0, 0, 0 };
                    else if (ascii_ci_equals(word, "y"))
                        turned = { 0, 1, 0, 0 };
                    else if (ascii_ci_equals(word, "z"))
                        turned = { 0, 0, 1, 0 };
                    else
                        return;
                } else if (is_axis_number) {
                    // The three numbers stand together, before the angle or after it.
                    if (named || axis.size() >= 3 || axis_ended)
                        return;
                    axis.push_back(value->token().numeric_value);
                } else if (std::optional<float> const degrees = parse_angle(*value)) {
                    if (angle || (!axis.empty() && axis.size() != 3))
                        return;
                    angle = static_cast<double>(*degrees);
                } else {
                    return;
                }
            }
            if (!angle || (!axis.empty() && axis.size() != 3))
                return;
            if (axis.size() == 3) {
                turned = { axis[0], axis[1], axis[2], 0 };
                // An axis of the page's own is written by its name, turned
                // the way that keeps the name's direction.
                int const along = (axis[0] != 0) + (axis[1] != 0) + (axis[2] != 0);
                if (along == 1) {
                    double const sign = axis[0] + axis[1] + axis[2] < 0 ? -1 : 1;
                    turned = { axis[0] != 0 ? 1.0 : 0.0, axis[1] != 0 ? 1.0 : 0.0, axis[2] != 0 ? 1.0 : 0.0, 0 };
                    angle = *angle * sign;
                }
            }
            turned.degrees = *angle;
            edit_transforms(style, [&](Transforms& t) { t.rotate = turned; });
            return;
        }
        if (name == "scale") {
            // none | [ <number> | <percentage> ]{1,3}
            if (values.size() == 1 && is_ident(values[0], "none")) {
                edit_transforms(style, [](Transforms& t) { t.scale.reset(); });
                return;
            }
            if (values.empty() || values.size() > 3)
                return;
            double factors[3] = { 1, 1, 1 };
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (std::optional<double> const plain = parse_number_value(*values[i]))
                    factors[i] = *plain;
                else if (std::optional<double> const percent = parse_percentage_value(*values[i]))
                    factors[i] = *percent / 100.0;
                else
                    return;
            }
            if (values.size() == 1)
                factors[1] = factors[0];
            edit_transforms(style, [&](Transforms& t) { t.scale = ScaleValue { factors[0], factors[1], factors[2] }; });
            return;
        }
        if (name == "transform-origin" || name == "-webkit-transform-origin") {
            // One or two places, and a length out of the page after two.
            Values places = values;
            double z = 0;
            if (places.size() == 3) {
                std::optional<LengthPercent> const depth = parse_length_percent(*places[2], context, false, false);
                if (!depth)
                    return;
                z = static_cast<double>(depth->value);
                places.pop_back();
            }
            TransformLength x;
            TransformLength y;
            if (!parse_origin_pair(places, context, x, y))
                return;
            edit_transforms(style, [&](Transforms& t) {
                t.origin_x = x;
                t.origin_y = y;
                t.origin_z = z;
                t.origin_set = true;
            });
            return;
        }
        if (name == "perspective-origin" || name == "-webkit-perspective-origin") {
            TransformLength x;
            TransformLength y;
            if (!parse_origin_pair(values, context, x, y))
                return;
            edit_transforms(style, [&](Transforms& t) {
                t.perspective_origin_x = x;
                t.perspective_origin_y = y;
            });
            return;
        }
        if (name == "transform-box") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            TransformBox box = TransformBox::ViewBox;
            if (ascii_ci_equals(keyword, "view-box"))
                box = TransformBox::ViewBox;
            else if (ascii_ci_equals(keyword, "content-box"))
                box = TransformBox::ContentBox;
            else if (ascii_ci_equals(keyword, "border-box"))
                box = TransformBox::BorderBox;
            else if (ascii_ci_equals(keyword, "fill-box"))
                box = TransformBox::FillBox;
            else if (ascii_ci_equals(keyword, "stroke-box"))
                box = TransformBox::StrokeBox;
            else
                return;
            edit_transforms(style, [&](Transforms& t) { t.box = box; });
            return;
        }
        if (name == "transform-style" || name == "-webkit-transform-style") {
            if (values.size() != 1 || (!is_ident(values[0], "flat") && !is_ident(values[0], "preserve-3d")))
                return;
            bool const kept = is_ident(values[0], "preserve-3d");
            edit_transforms(style, [&](Transforms& t) { t.preserve_3d = kept; });
            return;
        }
        if (name == "backface-visibility" || name == "-webkit-backface-visibility") {
            if (values.size() != 1 || (!is_ident(values[0], "visible") && !is_ident(values[0], "hidden")))
                return;
            bool const hidden = is_ident(values[0], "hidden");
            edit_transforms(style, [&](Transforms& t) { t.backface_hidden = hidden; });
            return;
        }
        if (name == "pointer-events") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            // SVG's own values — visiblePainted, fill, stroke, all and the
            // rest — say which part of a shape hears the pointer; on a box
            // every one of them means it does.
            static constexpr std::string_view heard[] = { "auto", "visiblepainted", "visiblefill",
                "visiblestroke", "visible", "painted", "fill", "stroke", "bounding-box", "all" };
            if (ascii_ci_equals(keyword, "none")) {
                style.pointer_events = false;
                style.pointer_events_keyword = 0;
            } else {
                for (std::size_t i = 0; i < std::size(heard); ++i) {
                    if (ascii_ci_equals(keyword, heard[i])) {
                        style.pointer_events = true;
                        style.pointer_events_keyword = static_cast<std::uint8_t>(i);
                    }
                }
            }
            return;
        }
        if (name == "cursor") {
            // [ <image> [ <x> <y> ]? , ]* <keyword> (CSS UI 4 §8.1.1): the
            // keyword that ends the list is what the pointer shows; the
            // images before it are passed over, each held to its shape (an
            // image, then nothing or two numbers) so that a list no engine
            // would take is not taken here. The -webkit- spellings are the
            // ones pages still write for four of the keywords.
            std::size_t at = 0;
            while (at < values.size()) {
                std::size_t end = at;
                while (end < values.size() && !values[end]->is_token(Token::Type::Comma))
                    ++end;
                if (end == values.size())
                    break; // the last item: the keyword
                bool const image = values[at]->is_token(Token::Type::Url)
                    || (values[at]->is_function() && !values[at]->function().name.empty());
                std::size_t const coordinates = end - at - 1;
                bool numbers = coordinates == 0 || coordinates == 2;
                for (std::size_t i = at + 1; i < end; ++i)
                    numbers = numbers && values[i]->is_token(Token::Type::Number);
                if (!image || !numbers)
                    return;
                at = end + 1;
            }
            if (values.size() - at != 1 || !values[at]->is_token(Token::Type::Ident))
                return;
            std::string_view keyword = values[at]->token().value;
            for (std::string_view const prefixed : { "-webkit-grab", "-webkit-grabbing", "-webkit-zoom-in", "-webkit-zoom-out" }) {
                if (ascii_ci_equals(keyword, prefixed))
                    keyword = prefixed.substr(8);
            }
            for (std::size_t i = 0; i < std::size(cursor_keywords); ++i) {
                if (ascii_ci_equals(keyword, cursor_keywords[i]))
                    style.cursor = static_cast<Cursor>(i);
            }
            return;
        }
        if (name == "interactivity") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "inert"))
                style.inert = true;
            else if (ascii_ci_equals(keyword, "auto"))
                style.inert = false;
            return;
        }
        if (name == "visibility") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "visible"))
                style.visibility = Visibility::Visible;
            else if (ascii_ci_equals(keyword, "hidden") || ascii_ci_equals(keyword, "collapse"))
                style.visibility = Visibility::Hidden;
            return;
        }
        if (name == "opacity") {
            if (values.size() != 1 || !values[0]->is_token())
                return;
            Token const& token = values[0]->token();
            double amount;
            if (token.type == Token::Type::Number)
                amount = token.numeric_value;
            else if (token.type == Token::Type::Percentage)
                amount = token.numeric_value / 100.0;
            else
                return;
            style.opacity = static_cast<float>(std::clamp(amount, 0.0, 1.0));
            return;
        }
        if (name == "filter" || name == "-webkit-filter" || name == "backdrop-filter" || name == "-webkit-backdrop-filter") {
            std::optional<FilterList> list = parse_filter_list(values, context, style.color);
            if (!list)
                return;
            std::shared_ptr<FilterList const>& held = name.ends_with("backdrop-filter") ? style.backdrop_filter : style.filter;
            held = list->empty() ? nullptr : std::make_shared<FilterList const>(std::move(*list));
            return;
        }
        if (name == "clip") {
            // auto | rect(<top>, <right>, <bottom>, <left>), each a length or
            // auto; the commas may be left out, as CSS 2.1 wrote it.
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "auto")) {
                style.clip.reset();
                return;
            }
            ComponentValue const& function = *values[0];
            if (!function.is_function() || !ascii_ci_equals(function.function().name, "rect"))
                return;
            std::vector<ComponentValue const*> sides;
            bool commas = false;
            for (ComponentValue const& part : function.function().values) {
                if (part.is_token(Token::Type::Whitespace))
                    continue;
                if (part.is_token(Token::Type::Comma)) {
                    commas = true;
                    continue;
                }
                sides.push_back(&part);
            }
            if (sides.size() != 4)
                return;
            std::size_t comma_count = 0;
            for (ComponentValue const& part : function.function().values)
                comma_count += part.is_token(Token::Type::Comma) ? 1 : 0;
            if (commas && comma_count != 3)
                return;
            ComputedStyle::ClipRect rect;
            std::optional<float>* const slots[] = { &rect.top, &rect.right, &rect.bottom, &rect.left };
            for (std::size_t i = 0; i < 4; ++i) {
                if (is_ident(sides[i], "auto"))
                    continue;
                std::optional<LengthPercent> const length = parse_length_percent(*sides[i], context, false, false);
                if (!length || length->kind != LengthPercent::Kind::Px)
                    return;
                *slots[i] = length->value;
            }
            style.clip = rect;
            return;
        }
        if (name == "clip-path" || name == "-webkit-clip-path") {
            if (std::optional<std::shared_ptr<ClipPath const>> clip = parse_clip_path(values, context))
                style.clip_path = std::move(*clip);
            return;
        }
        if (name == "shape-outside") {
            // none | [ <basic-shape> || <shape-box> ] | <image> (css-shapes-1 §6.1)
            ShapeOutside next;
            if (values.size() == 1 && (values[0]->is_token(Token::Type::Url) || values[0]->is_function())) {
                if (std::optional<BackgroundImage> image = parse_background_image(*values[0], context, style.color, base))
                    next.image = std::move(*image);
            }
            if (next.image.none()) {
                // The boxes of clip-path that are SVG's are not a float's.
                for (ComponentValue const* value : values) {
                    for (std::string_view const word : { "fill-box", "stroke-box", "view-box" }) {
                        if (is_ident(value, word))
                            return;
                    }
                }
                std::optional<std::shared_ptr<ClipPath const>> shape = parse_clip_path(values, context, ClipPath::Box::Margin);
                if (!shape)
                    return;
                next.shape = std::move(*shape);
            }
            edit_shape_outside(style, [&](ShapeOutside& s) {
                s.shape = next.shape;
                s.image = next.image;
            });
            return;
        }
        if (name == "shape-margin") {
            LengthPercent margin;
            if (values.size() != 1)
                return;
            std::optional<LengthPercent> const length = parse_length_percent(*values[0], context, false);
            if (!length || length->is_content_size())
                return;
            margin = *length;
            if (margin.kind != LengthPercent::Kind::Calc && margin.kind != LengthPercent::Kind::Math && margin.value < 0) {
                if (!values[0]->is_function())
                    return;
                margin.value = 0;
            }
            edit_shape_outside(style, [&](ShapeOutside& s) { s.margin = margin; });
            return;
        }
        if (name == "shape-image-threshold") {
            if (values.size() != 1)
                return;
            std::optional<double> amount = parse_number_value(*values[0]);
            if (!amount) {
                amount = parse_percentage_value(*values[0]);
                if (!amount)
                    return;
                *amount /= 100;
            }
            edit_shape_outside(style, [&](ShapeOutside& s) { s.threshold = static_cast<float>(std::clamp(*amount, 0.0, 1.0)); });
            return;
        }
        if (name == "user-select" || name == "-webkit-user-select") {
            static constexpr std::pair<std::string_view, UserSelect> words[] = {
                { "auto", UserSelect::Auto },
                { "text", UserSelect::Text },
                { "none", UserSelect::None },
                { "contain", UserSelect::Contain },
                { "all", UserSelect::All },
            };
            if (values.size() != 1)
                return;
            for (auto const& [word, value] : words) {
                if (is_ident(values[0], word)) {
                    style.user_select = value;
                    return;
                }
            }
            return;
        }
        if (name == "isolation") {
            // auto | isolate (compositing-1 §3.3)
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "isolate"))
                style.isolate = true;
            else if (is_ident(values[0], "auto"))
                style.isolate = false;
            return;
        }
        if (name == "mix-blend-mode" || name == "background-blend-mode") {
            // <blend-mode> | plus-lighter; or one <blend-mode> for each layer
            auto const named = [](std::vector<ComponentValue const*> const& words) -> std::optional<BlendMode> {
                if (words.size() != 1)
                    return std::nullopt;
                for (std::size_t i = 0; i < std::size(blend_mode_keywords); ++i) {
                    if (is_ident(words[0], blend_mode_keywords[i]))
                        return static_cast<BlendMode>(i);
                }
                return std::nullopt;
            };
            if (name == "mix-blend-mode") {
                if (std::optional<BlendMode> const mode = named(values))
                    style.mix_blend = *mode;
                return;
            }
            std::vector<BlendMode> modes;
            for (std::vector<ComponentValue const*> const& layer : split_commas(values)) {
                std::optional<BlendMode> const mode = named(layer);
                if (!mode || *mode == BlendMode::PlusLighter)
                    return;
                modes.push_back(*mode);
            }
            style.background_blends = std::make_shared<std::vector<BlendMode> const>(std::move(modes));
            return;
        }
        if (name == "accent-color" || name == "caret-color") {
            // auto | <color> (css-ui-4 §5), and for the caret a second of the
            // same: the color of a letter the caret covers.
            if (values.empty() || values.size() > (name == "caret-color" ? 2u : 1u))
                return;
            std::array<ChosenColor, 2> chosen;
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (is_ident(values[i], "auto"))
                    continue;
                if (is_ident(values[i], "currentcolor")) {
                    chosen[i].kind = ChosenColor::Kind::Current;
                } else if (std::optional<Color> const parsed = parse_color_component(*values[i], style.color)) {
                    chosen[i] = { ChosenColor::Kind::Own, *parsed };
                } else {
                    return;
                }
            }
            if (name == "accent-color") {
                style.accent_color = chosen[0];
            } else {
                style.caret_color = chosen[0];
                style.caret_text_color = chosen[1];
            }
            return;
        }
        if (name == "-webkit-text-fill-color" || name.starts_with("-webkit-text-stroke")) {
            // <color>; or <line-width> || <color> (the Compatibility Standard §4.3)
            if (values.empty() || values.size() > 2 || (values.size() == 2 && name != "-webkit-text-stroke"))
                return;
            bool const takes_width = name == "-webkit-text-stroke" || name == "-webkit-text-stroke-width";
            bool const takes_color = name != "-webkit-text-stroke-width";
            std::optional<float> width;
            std::optional<std::optional<Color>> color; // set: written; its value none: currentColor
            for (ComponentValue const* value : values) {
                if (takes_width && !width) {
                    if (std::optional<float> const keyword = is_ident(value, "thin") ? std::optional(1.0f)
                            : is_ident(value, "medium")                             ? std::optional(3.0f)
                            : is_ident(value, "thick")                              ? std::optional(5.0f)
                                                                                    : std::nullopt) {
                        width = *keyword;
                        continue;
                    }
                    if (std::optional<LengthPercent> const length = parse_length_percent(*value, context, false);
                        length && length->kind == LengthPercent::Kind::Px && length->value >= 0) {
                        width = length->value;
                        continue;
                    }
                }
                if (!takes_color || color)
                    return;
                if (is_ident(value, "currentcolor"))
                    color.emplace(std::nullopt);
                else if (std::optional<Color> const parsed = parse_color_component(*value, style.color))
                    color.emplace(*parsed);
                else
                    return;
            }
            if (name == "-webkit-text-fill-color") {
                if (color)
                    style.text_fill_color = *color;
                return;
            }
            if (takes_width)
                style.text_stroke_width = width.value_or(0);
            if (takes_color)
                style.text_stroke_color = color.value_or(std::nullopt);
            return;
        }
        if (name == "perspective") {
            // none | <length [0,∞]> (css-transforms-2 §9)
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "none")) {
                style.perspective.reset();
                return;
            }
            std::optional<LengthPercent> const length = parse_length_percent(*values[0], context, false);
            if (!length || length->kind != LengthPercent::Kind::Px || length->value < 0)
                return;
            style.perspective = length->value;
            return;
        }
        if (name == "contain") {
            // none | strict | content | [ [size | inline-size] || layout || style || paint ]
            // (css-contain-2 §2); strict is all four, content all but size.
            std::uint8_t bits = 0;
            if (values.size() == 1 && is_ident(values[0], "none")) {
                style.contain = 0;
                return;
            }
            if (values.size() == 1 && (is_ident(values[0], "strict") || is_ident(values[0], "content"))) {
                style.contain = ComputedStyle::contain_layout | ComputedStyle::contain_style | ComputedStyle::contain_paint
                    | (is_ident(values[0], "strict") ? ComputedStyle::contain_size : 0);
                return;
            }
            for (ComponentValue const* value : values) {
                std::uint8_t bit = 0;
                if (is_ident(value, "size"))
                    bit = ComputedStyle::contain_size;
                else if (is_ident(value, "inline-size"))
                    bit = ComputedStyle::contain_inline_size;
                else if (is_ident(value, "layout"))
                    bit = ComputedStyle::contain_layout;
                else if (is_ident(value, "style"))
                    bit = ComputedStyle::contain_style;
                else if (is_ident(value, "paint"))
                    bit = ComputedStyle::contain_paint;
                // A word twice, a word this property does not have, and
                // size beside inline-size are all invalid.
                if (bit == 0 || (bits & bit) != 0)
                    return;
                bits |= bit;
            }
            if (bits == 0 || (bits & (ComputedStyle::contain_size | ComputedStyle::contain_inline_size)) == (ComputedStyle::contain_size | ComputedStyle::contain_inline_size))
                return;
            style.contain = bits;
            return;
        }
        if (name == "content-visibility") {
            using V = ComputedStyle::ContentVisibility;
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "visible"))
                style.content_visibility = V::Visible;
            else if (is_ident(values[0], "auto"))
                style.content_visibility = V::Auto;
            else if (is_ident(values[0], "hidden"))
                style.content_visibility = V::Hidden;
            return;
        }
        if (name == "contain-intrinsic-width" || name == "contain-intrinsic-height" || name == "contain-intrinsic-size") {
            // none | <length [0,∞]> | auto [ none | <length [0,∞]> ]
            // (css-sizing-4 §6.1); the shorthand takes one for both axes or
            // the width's and then the height's.
            using Intrinsic = ComputedStyle::ContainIntrinsic;
            std::vector<Intrinsic> sizes;
            std::size_t i = 0;
            while (i < values.size()) {
                Intrinsic size;
                if (is_ident(values[i], "auto")) {
                    size.automatic = true;
                    if (++i == values.size())
                        return;
                }
                if (is_ident(values[i], "none")) {
                    ++i;
                } else {
                    std::optional<LengthPercent> const length = parse_length_percent(*values[i], context, false, false);
                    if (!length || length->kind != LengthPercent::Kind::Px || length->value < 0)
                        return;
                    size.length = length->value;
                    ++i;
                }
                sizes.push_back(size);
            }
            if (sizes.empty() || sizes.size() > (name == "contain-intrinsic-size" ? 2u : 1u))
                return;
            if (name == "contain-intrinsic-width")
                style.contain_intrinsic_width = sizes[0];
            else if (name == "contain-intrinsic-height")
                style.contain_intrinsic_height = sizes[0];
            else {
                style.contain_intrinsic_width = sizes[0];
                style.contain_intrinsic_height = sizes.size() > 1 ? sizes[1] : sizes[0];
            }
            return;
        }
        if (name == "container-type" || name == "container-name" || name == "container") {
            // container-type: normal | [ [ size | inline-size ] || scroll-state || anchored ];
            // container-name: none | <custom-ident>+; container: the name,
            // then a slash and the type (css-conditional-5 §6).
            auto const parse_type = [](std::span<ComponentValue const* const> words) -> std::optional<std::uint8_t> {
                if (words.size() == 1 && is_ident(words[0], "normal"))
                    return std::uint8_t { 0 };
                std::uint8_t type = 0;
                for (ComponentValue const* word : words) {
                    std::uint8_t bit = 0;
                    if (is_ident(word, "size"))
                        bit = ComputedStyle::container_size;
                    else if (is_ident(word, "inline-size"))
                        bit = ComputedStyle::container_inline_size;
                    else if (is_ident(word, "scroll-state"))
                        bit = ComputedStyle::container_scroll_state;
                    else if (is_ident(word, "anchored"))
                        bit = ComputedStyle::container_anchored;
                    if (bit == 0 || (type & bit) != 0)
                        return std::nullopt;
                    type |= bit;
                }
                if (type == 0 || (type & (ComputedStyle::container_size | ComputedStyle::container_inline_size)) == (ComputedStyle::container_size | ComputedStyle::container_inline_size))
                    return std::nullopt;
                return type;
            };
            auto const parse_names = [](std::span<ComponentValue const* const> words) -> std::optional<std::vector<std::string>> {
                if (words.size() == 1 && is_ident(words[0], "none"))
                    return std::vector<std::string> {};
                std::vector<std::string> names;
                for (ComponentValue const* word : words) {
                    if (!word->is_token(Token::Type::Ident))
                        return std::nullopt;
                    std::string_view const text = word->token().value;
                    // <custom-ident> excludes the CSS-wide keywords and
                    // `default`; a container name excludes none, and, or and
                    // not too, which a query would read as its own words.
                    for (std::string_view const reserved : { "none", "and", "or", "not", "default", "initial", "inherit",
                             "unset", "revert", "revert-layer" }) {
                        if (ascii_ci_equals(text, reserved))
                            return std::nullopt;
                    }
                    names.emplace_back(text);
                }
                if (names.empty())
                    return std::nullopt;
                return names;
            };
            if (name == "container-type") {
                if (std::optional<std::uint8_t> const type = parse_type(values))
                    style.container_type = *type;
                return;
            }
            if (name == "container-name") {
                if (std::optional<std::vector<std::string>> names = parse_names(values))
                    style.container_names = std::move(*names);
                return;
            }
            std::size_t slash = values.size();
            for (std::size_t i = 0; i < values.size(); ++i) {
                if (values[i]->is_token(Token::Type::Delim) && values[i]->token().delim == U'/') {
                    slash = i;
                    break;
                }
            }
            std::span<ComponentValue const* const> const all(values);
            std::optional<std::vector<std::string>> names = parse_names(all.first(slash));
            std::optional<std::uint8_t> const type
                = slash == values.size() ? std::optional<std::uint8_t>(0) : parse_type(all.subspan(slash + 1));
            if (!names || !type)
                return;
            style.container_names = std::move(*names);
            style.container_type = *type;
            return;
        }
        if (name == "will-change") {
            // auto | <animateable-feature># (css-will-change-1 §3): scroll-position,
            // contents, or a property's name; the CSS-wide keywords, `auto`
            // in a list, `will-change` itself and `none` are not names.
            if (values.size() == 1 && is_ident(values[0], "auto")) {
                style.will_change.reset();
                style.will_change_stacks = false;
                style.will_change_contains = false;
                return;
            }
            std::string text;
            bool stacks = false;
            bool contains = false;
            bool wants_name = true;
            for (ComponentValue const* value : values) {
                if (value->is_token(Token::Type::Comma)) {
                    if (wants_name)
                        return;
                    wants_name = true;
                    continue;
                }
                if (!wants_name || !value->is_token(Token::Type::Ident))
                    return;
                std::string const feature = lowercase_name(value->token().value);
                static constexpr std::string_view refused[] = { "auto", "will-change", "none", "all", "initial", "inherit", "unset", "revert", "revert-layer", "default" };
                if (std::find(std::begin(refused), std::end(refused), feature) != std::end(refused))
                    return;
                static constexpr std::string_view holding[] = { "transform", "translate", "rotate", "scale", "perspective", "filter", "backdrop-filter", "contain" };
                static constexpr std::string_view stacking[] = { "opacity", "isolation", "clip-path", "mask", "mask-image", "mask-border", "mix-blend-mode", "z-index", "position" };
                if (std::find(std::begin(holding), std::end(holding), feature) != std::end(holding))
                    stacks = contains = true;
                else if (std::find(std::begin(stacking), std::end(stacking), feature) != std::end(stacking))
                    stacks = true;
                text += (text.empty() ? "" : ", ") + feature;
                wants_name = false;
            }
            if (wants_name)
                return;
            style.will_change = std::make_shared<std::string const>(std::move(text));
            style.will_change_stacks = stacks;
            style.will_change_contains = contains;
            return;
        }
        // --- SVG's painting properties (SVG 2 §13) ---------------------------------
        if (name == "fill" || name == "stroke") {
            // none | currentColor | <color> | url(#id) [none | <color>]
            SvgPaint paint;
            ComponentValue const& first = *values[0];
            if (first.is_token(Token::Type::Ident) && ascii_ci_equals(first.token().value, "none")) {
                if (values.size() != 1)
                    return;
                paint = SvgPaint::none();
            } else if (first.is_token(Token::Type::Ident) && ascii_ci_equals(first.token().value, "currentcolor")) {
                if (values.size() != 1)
                    return;
                paint.kind = SvgPaint::Kind::CurrentColor;
            } else if (std::optional<std::string> const url = url_of(first)) {
                if (values.size() > 2 || url->empty() || url->front() != '#')
                    return;
                paint.kind = SvgPaint::Kind::Reference;
                paint.reference = url->substr(1);
                if (values.size() == 2) {
                    ComponentValue const& fallback = *values[1];
                    if (fallback.is_token(Token::Type::Ident) && ascii_ci_equals(fallback.token().value, "none")) {
                        paint.has_fallback = false;
                    } else if (std::optional<Color> const color = parse_color_component(fallback, style.color)) {
                        paint.has_fallback = true;
                        paint.color = *color;
                    } else {
                        return;
                    }
                }
            } else if (values.size() == 1) {
                std::optional<Color> const color = parse_color_component(first, style.color);
                if (!color)
                    return;
                paint.kind = SvgPaint::Kind::Color;
                paint.color = *color;
            } else {
                return;
            }
            (name == "fill" ? style.fill : style.stroke) = std::move(paint);
            return;
        }
        if (name == "fill-opacity" || name == "stroke-opacity" || name == "stop-opacity") {
            if (values.size() != 1 || !values[0]->is_token())
                return;
            Token const& token = values[0]->token();
            double amount;
            if (token.type == Token::Type::Number)
                amount = token.numeric_value;
            else if (token.type == Token::Type::Percentage)
                amount = token.numeric_value / 100.0;
            else
                return;
            float const value = static_cast<float>(std::clamp(amount, 0.0, 1.0));
            if (name == "fill-opacity")
                style.fill_opacity = value;
            else if (name == "stroke-opacity")
                style.stroke_opacity = value;
            else
                style.stop_opacity = value;
            return;
        }
        if (name == "stroke-width") {
            if (values.size() != 1)
                return;
            // A bare number is a length in user units, which are px.
            if (values[0]->is_token(Token::Type::Number)) {
                double const number = values[0]->token().numeric_value;
                if (number >= 0)
                    style.stroke_width = LengthPercent::px(static_cast<float>(number));
                return;
            }
            if (std::optional<LengthPercent> const length = parse_length_percent(*values[0], context, false)) {
                if (length->value >= 0)
                    style.stroke_width = *length;
            }
            return;
        }
        if (name == "stroke-miterlimit") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Number))
                return;
            double const number = values[0]->token().numeric_value;
            if (number >= 1)
                style.stroke_miterlimit = static_cast<float>(number);
            return;
        }
        if (name == "stroke-dashoffset") {
            if (values.size() != 1)
                return;
            if (values[0]->is_token(Token::Type::Number)) {
                style.stroke_dashoffset = static_cast<float>(values[0]->token().numeric_value);
                return;
            }
            if (std::optional<LengthPercent> const length = parse_length_percent(*values[0], context, false, false))
                style.stroke_dashoffset = length->value;
            return;
        }
        if (name == "stroke-dasharray") {
            // none | a list of lengths and numbers, commas or spaces between
            if (values.size() == 1 && values[0]->is_token(Token::Type::Ident)
                && ascii_ci_equals(values[0]->token().value, "none")) {
                style.stroke_dasharray = nullptr;
                return;
            }
            std::vector<float> dashes;
            for (ComponentValue const* const value : values) {
                if (value->is_token(Token::Type::Comma))
                    continue;
                if (value->is_token(Token::Type::Number)) {
                    double const number = value->token().numeric_value;
                    if (number < 0)
                        return;
                    dashes.push_back(static_cast<float>(number));
                    continue;
                }
                std::optional<LengthPercent> const length = parse_length_percent(*value, context, false, false);
                if (!length || length->value < 0)
                    return;
                dashes.push_back(length->value);
            }
            if (dashes.empty())
                return;
            style.stroke_dasharray = std::make_shared<std::vector<float> const>(std::move(dashes));
            return;
        }
        if (name == "fill-rule") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "nonzero"))
                style.fill_rule = FillRule::NonZero;
            else if (ascii_ci_equals(keyword, "evenodd"))
                style.fill_rule = FillRule::EvenOdd;
            return;
        }
        if (name == "stroke-linecap") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "butt"))
                style.stroke_linecap = StrokeLineCap::Butt;
            else if (ascii_ci_equals(keyword, "round"))
                style.stroke_linecap = StrokeLineCap::Round;
            else if (ascii_ci_equals(keyword, "square"))
                style.stroke_linecap = StrokeLineCap::Square;
            return;
        }
        if (name == "stroke-linejoin") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "miter") || ascii_ci_equals(keyword, "miter-clip")
                || ascii_ci_equals(keyword, "arcs"))
                style.stroke_linejoin = StrokeLineJoin::Miter;
            else if (ascii_ci_equals(keyword, "round"))
                style.stroke_linejoin = StrokeLineJoin::Round;
            else if (ascii_ci_equals(keyword, "bevel"))
                style.stroke_linejoin = StrokeLineJoin::Bevel;
            return;
        }
        if (name == "stop-color") {
            (void)one_color(style.stop_color);
            return;
        }
        // --- The rest of SVG's properties -------------------------------------------
        auto const one_of = [&](std::span<std::string_view const> keywords) -> std::optional<std::size_t> {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return std::nullopt;
            for (std::size_t i = 0; i < keywords.size(); ++i) {
                if (ascii_ci_equals(values[0]->token().value, keywords[i]))
                    return i;
            }
            return std::nullopt;
        };
        if (name == "clip-rule") {
            static constexpr std::string_view keywords[] = { "nonzero", "evenodd" };
            if (std::optional<std::size_t> const which = one_of(keywords))
                style.clip_rule = static_cast<FillRule>(*which);
            return;
        }
        if (name == "color-interpolation" || name == "color-interpolation-filters") {
            static constexpr std::string_view keywords[] = { "auto", "srgb", "linearrgb" };
            if (std::optional<std::size_t> const which = one_of(keywords))
                (name == "color-interpolation" ? style.color_interpolation : style.color_interpolation_filters) = static_cast<SvgColorSpace>(*which);
            return;
        }
        if (name == "shape-rendering") {
            static constexpr std::string_view keywords[] = { "auto", "optimizespeed", "crispedges", "geometricprecision" };
            if (std::optional<std::size_t> const which = one_of(keywords))
                style.shape_rendering = static_cast<ShapeRendering>(*which);
            return;
        }
        if (name == "text-rendering") {
            static constexpr std::string_view keywords[] = { "auto", "optimizespeed", "optimizelegibility", "geometricprecision" };
            if (std::optional<std::size_t> const which = one_of(keywords))
                style.text_rendering = static_cast<TextRendering>(*which);
            return;
        }
        if (name == "text-anchor") {
            static constexpr std::string_view keywords[] = { "start", "middle", "end" };
            if (std::optional<std::size_t> const which = one_of(keywords))
                style.text_anchor = static_cast<TextAnchor>(*which);
            return;
        }
        if (name == "vector-effect") {
            static constexpr std::string_view keywords[] = { "none", "non-scaling-stroke", "non-scaling-size", "non-rotation",
                "fixed-position" };
            if (std::optional<std::size_t> const which = one_of(keywords))
                edit_svg_geometry(style, [&](SvgGeometry& g) { g.vector_effect = static_cast<VectorEffect>(*which); });
            return;
        }
        if (name == "paint-order") {
            // normal | [ fill || stroke || markers ]
            if (values.size() == 1 && is_ident(values[0], "normal")) {
                style.paint_order = PaintOrder::Normal;
                return;
            }
            std::vector<int> parts; // 0 fill, 1 stroke, 2 markers
            for (ComponentValue const* const value : values) {
                int const part = is_ident(value, "fill") ? 0 : is_ident(value, "stroke") ? 1 : is_ident(value, "markers") ? 2 : -1;
                if (part < 0 || std::find(parts.begin(), parts.end(), part) != parts.end())
                    return;
                parts.push_back(part);
            }
            if (parts.empty())
                return;
            // The parts not named follow in the usual order; the spelling
            // kept is the shortest that says the same order.
            for (int part = 0; part < 3; ++part) {
                if (std::find(parts.begin(), parts.end(), part) == parts.end())
                    parts.push_back(part);
            }
            style.paint_order = parts[0] == 0 ? (parts[1] == 1 ? PaintOrder::Fill : PaintOrder::FillMarkers)
                : parts[0] == 1               ? (parts[1] == 0 ? PaintOrder::Stroke : PaintOrder::StrokeMarkers)
                                              : (parts[1] == 0 ? PaintOrder::Markers : PaintOrder::MarkersStroke);
            return;
        }
        if (name == "marker" || name == "marker-start" || name == "marker-mid" || name == "marker-end") {
            // none | <url>
            if (values.size() != 1)
                return;
            MarkerReference reference;
            if (!is_ident(values[0], "none")) {
                std::optional<std::string> const url = url_of(*values[0]);
                if (!url)
                    return;
                reference = std::make_shared<std::string const>(*url);
            }
            if (name == "marker" || name == "marker-start")
                style.marker_start = reference;
            if (name == "marker" || name == "marker-mid")
                style.marker_mid = reference;
            if (name == "marker" || name == "marker-end")
                style.marker_end = reference;
            return;
        }
        if (name == "cx" || name == "cy" || name == "x" || name == "y" || name == "r" || name == "rx" || name == "ry") {
            // <length-percentage>, and for the two corner radii `auto`; a
            // radius is never negative.
            if (values.size() != 1)
                return;
            bool const radius = name == "r" || name == "rx" || name == "ry";
            std::optional<LengthPercent> length = parse_length_percent(*values[0], context, name == "rx" || name == "ry");
            if (!length)
                return;
            if (radius && (length->kind == LengthPercent::Kind::Px || length->kind == LengthPercent::Kind::Percent) && length->value < 0) {
                // Written below zero it is no value; worked out below zero
                // by a calc(), it is zero.
                if (!values[0]->is_function())
                    return;
                length->value = 0;
            }
            edit_svg_geometry(style, [&](SvgGeometry& g) {
                (name == "cx" ? g.cx : name == "cy" ? g.cy : name == "x" ? g.x : name == "y" ? g.y : name == "r" ? g.r : name == "rx" ? g.rx : g.ry)
                    = *length;
            });
            return;
        }
        if (name == "d") {
            // none | path(<string>)
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "none")) {
                edit_svg_geometry(style, [](SvgGeometry& g) { g.d = nullptr; });
                return;
            }
            if (!values[0]->is_function() || !ascii_ci_equals(values[0]->function().name, "path"))
                return;
            std::string const* data = nullptr;
            for (ComponentValue const& inner : values[0]->function().values) {
                if (inner.is_token(Token::Type::Whitespace))
                    continue;
                if (!inner.is_token(Token::Type::String) || data != nullptr)
                    return;
                data = &inner.token().value;
            }
            if (data == nullptr)
                return;
            // An empty path is none; one that is not whole is no value.
            std::optional<std::string> canonical = svg::canonical_path_data(*data);
            if (!canonical)
                return;
            edit_svg_geometry(style, [&](SvgGeometry& g) {
                g.d = canonical->empty() ? nullptr : std::make_shared<std::string const>(std::move(*canonical));
            });
            return;
        }
        if (name == "flood-color" || name == "lighting-color") {
            if (values.size() != 1)
                return;
            bool const current = is_ident(values[0], "currentcolor");
            std::optional<Color> const color = parse_color_component(*values[0], style.color);
            if (!color)
                return;
            edit_svg_geometry(style, [&](SvgGeometry& g) {
                (name == "flood-color" ? g.flood_color : g.lighting_color) = *color;
                (name == "flood-color" ? g.flood_color_current : g.lighting_color_current) = current;
            });
            return;
        }
        if (name == "flood-opacity") {
            if (values.size() != 1 || !values[0]->is_token())
                return;
            Token const& token = values[0]->token();
            double amount;
            if (token.type == Token::Type::Number)
                amount = token.numeric_value;
            else if (token.type == Token::Type::Percentage)
                amount = token.numeric_value / 100.0;
            else
                return;
            edit_svg_geometry(style, [&](SvgGeometry& g) { g.flood_opacity = static_cast<float>(std::clamp(amount, 0.0, 1.0)); });
            return;
        }
        if (name == "position") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "static"))
                style.position = Position::Static;
            else if (ascii_ci_equals(keyword, "relative"))
                style.position = Position::Relative;
            else if (ascii_ci_equals(keyword, "absolute"))
                style.position = Position::Absolute;
            else if (ascii_ci_equals(keyword, "fixed"))
                style.position = Position::Fixed;
            else if (ascii_ci_equals(keyword, "sticky") || ascii_ci_equals(keyword, "-webkit-sticky"))
                style.position = Position::Sticky;
            return;
        }
        if (name == "top" || name == "right" || name == "bottom" || name == "left") {
            LengthPercent& side = name == "top" ? style.top
                : name == "right"               ? style.right
                : name == "bottom"              ? style.bottom
                                                : style.left;
            one_length(side, true);
            return;
        }
        if (name == "inset") {
            four_lengths(style.top, style.right, style.bottom, style.left, true);
            return;
        }
        if (name == "z-index") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "auto")) {
                style.z_index = std::nullopt;
            } else if (values[0]->is_token(Token::Type::Number)) {
                Token const& token = values[0]->token();
                // An integer outside the supported range is clamped to it
                // (css-values-4 §5.1), not converted through undefined
                // behaviour.
                if (token.numeric_type == Token::NumericType::Integer)
                    style.z_index = static_cast<int>(std::clamp(token.numeric_value, -2147483648.0, 2147483647.0));
            }
            return;
        }
        if (name == "float") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "left"))
                style.floating = Float::Left;
            else if (ascii_ci_equals(keyword, "right"))
                style.floating = Float::Right;
            else if (ascii_ci_equals(keyword, "none"))
                style.floating = Float::None;
            return;
        }
        if (name == "aspect-ratio") {
            // auto || <ratio>, a ratio being <number> [ / <number> ]?; a
            // ratio with a zero in it is no ratio, and reads as auto.
            AspectRatio parsed;
            parsed.with_auto = false;
            bool any_ratio = false;
            for (std::size_t i = 0; i < values.size(); ++i) {
                ComponentValue const& value = *values[i];
                if (value.is_token(Token::Type::Ident) && ascii_ci_equals(value.token().value, "auto")) {
                    if (parsed.with_auto)
                        return;
                    parsed.with_auto = true;
                    continue;
                }
                if (!value.is_token(Token::Type::Number) || any_ratio || value.token().numeric_value < 0)
                    return;
                double const over = value.token().numeric_value;
                double under = 1;
                if (i + 1 < values.size() && values[i + 1]->is_token(Token::Type::Delim) && values[i + 1]->token().delim == U'/') {
                    if (i + 2 >= values.size() || !values[i + 2]->is_token(Token::Type::Number)
                        || values[i + 2]->token().numeric_value < 0)
                        return;
                    under = values[i + 2]->token().numeric_value;
                    i += 2;
                }
                any_ratio = true;
                if (over > 0 && under > 0)
                    parsed.ratio = static_cast<float>(over / under);
                else
                    parsed.with_auto = true; // a degenerate ratio behaves as auto
            }
            if (!any_ratio && !parsed.with_auto)
                return;
            style.aspect_ratio = parsed;
            return;
        }
        if (name == "object-fit") {
            // fill | none | [ contain | cover ] || scale-down (css-images-4 §4.1)
            bool contain = false;
            bool cover = false;
            bool down = false;
            bool alone = false;
            std::optional<ObjectFit> fit;
            for (ComponentValue const* value : values) {
                if (alone)
                    return;
                if (is_ident(value, "fill") || is_ident(value, "none")) {
                    if (contain || cover || down)
                        return;
                    fit = is_ident(value, "fill") ? ObjectFit::Fill : ObjectFit::None;
                    alone = true;
                } else if (is_ident(value, "contain") && !contain && !cover) {
                    contain = true;
                } else if (is_ident(value, "cover") && !contain && !cover) {
                    cover = true;
                } else if (is_ident(value, "scale-down") && !down) {
                    down = true;
                } else {
                    return;
                }
            }
            if (!fit) {
                if (!contain && !cover && !down)
                    return;
                fit = cover ? (down ? ObjectFit::CoverScaleDown : ObjectFit::Cover) : down ? ObjectFit::ScaleDown : ObjectFit::Contain;
            }
            style.object_fit = *fit;
            return;
        }
        if (name == "image-rendering") {
            static constexpr std::pair<std::string_view, ImageRendering> words[] = { { "auto", ImageRendering::Auto },
                { "smooth", ImageRendering::Smooth }, { "high-quality", ImageRendering::HighQuality },
                { "crisp-edges", ImageRendering::CrispEdges }, { "pixelated", ImageRendering::Pixelated },
                // The older names the engines still read.
                { "optimizequality", ImageRendering::Auto }, { "optimizespeed", ImageRendering::Pixelated },
                { "-webkit-optimize-contrast", ImageRendering::CrispEdges }, { "-moz-crisp-edges", ImageRendering::CrispEdges } };
            if (values.size() != 1)
                return;
            for (auto const& [word, rendering] : words) {
                if (is_ident(values[0], word))
                    style.image_rendering = rendering;
            }
            return;
        }
        if (name == "image-orientation") {
            // from-image | none: the angles and flips css-images-3 once had are gone from it.
            if (values.size() == 1 && is_ident(values[0], "none"))
                style.image_orientation_none = true;
            else if (values.size() == 1 && is_ident(values[0], "from-image"))
                style.image_orientation_none = false;
            return;
        }
        if (name == "image-resolution") {
            // [ from-image || <resolution> ] && snap? (css-images-4 §5.1):
            // `snap` stands before the other two or after them.
            ComputedStyle::ImageResolution parsed;
            bool resolved = false;
            bool snap_between = false;
            for (std::size_t i = 0; i < values.size(); ++i) {
                ComponentValue const* const value = values[i];
                if (is_ident(value, "snap") && !parsed.snap) {
                    parsed.snap = true;
                    snap_between = i != 0 && i + 1 != values.size();
                } else if (is_ident(value, "from-image") && !parsed.from_image) {
                    parsed.from_image = true;
                } else if (bool known = true; !resolved) {
                    std::optional<double> const dppx = resolution_dppx(*value, known);
                    if (!dppx)
                        return;
                    parsed.dppx = static_cast<float>(*dppx);
                    resolved = true;
                } else {
                    return;
                }
            }
            if (snap_between || (!resolved && !parsed.from_image))
                return;
            style.image_resolution = parsed;
            return;
        }
        if (name == "object-view-box") {
            if (values.size() == 1 && is_ident(values[0], "none")) {
                style.object_view_box = nullptr;
                return;
            }
            if (std::optional<ObjectViewBox> box = parse_object_view_box(values, context))
                style.object_view_box = std::make_shared<ObjectViewBox const>(std::move(*box));
            return;
        }
        if (name == "object-position") {
            // A <position> (css-values-4 §9): one or two values, or edges
            // with offsets from them, as a background's is written.
            std::optional<BackgroundPosition> const position = parse_position(values, 0, context);
            if (!position)
                return;
            style.object_position_x = position->x;
            style.object_position_y = position->y;
            return;
        }
        if (name == "box-sizing") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "border-box"))
                style.box_sizing = BoxSizing::BorderBox;
            else if (ascii_ci_equals(keyword, "content-box"))
                style.box_sizing = BoxSizing::ContentBox;
            return;
        }
        if (name == "appearance" || name == "-webkit-appearance") {
            // css-ui-4 §6.2: `none`, `auto`, and the compat keywords, each
            // of which is the platform's look for the element and computes
            // to itself.
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            for (std::size_t i = 0; i < std::size(appearance_keywords); ++i) {
                if (ascii_ci_equals(keyword, appearance_keywords[i])) {
                    style.appearance = static_cast<Appearance>(i);
                    return;
                }
            }
            return;
        }
        if (name == "clear") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "left"))
                style.clear = Clear::Left;
            else if (ascii_ci_equals(keyword, "right"))
                style.clear = Clear::Right;
            else if (ascii_ci_equals(keyword, "both"))
                style.clear = Clear::Both;
            else if (ascii_ci_equals(keyword, "none"))
                style.clear = Clear::None;
            return;
        }
        if (name == "overflow" || name == "overflow-x" || name == "overflow-y") {
            // One keyword, or one per axis. Any axis that is not visible
            // makes the box contain its floats and clip what it paints.
            if (values.empty() || values.size() > 2)
                return;
            std::vector<Overflow> written;
            for (ComponentValue const* value : values) {
                if (!value->is_token(Token::Type::Ident))
                    return;
                std::string_view const keyword = value->token().value;
                if (ascii_ci_equals(keyword, "visible"))
                    written.push_back(Overflow::Visible);
                else if (ascii_ci_equals(keyword, "clip"))
                    written.push_back(Overflow::Clip);
                else if (ascii_ci_equals(keyword, "hidden"))
                    written.push_back(Overflow::Hidden);
                else if (ascii_ci_equals(keyword, "auto")
                    || ascii_ci_equals(keyword, "overlay")) // the legacy spelling of auto
                    written.push_back(Overflow::Auto);
                else if (ascii_ci_equals(keyword, "scroll"))
                    written.push_back(Overflow::Scroll);
                else
                    return;
            }
            if (name == "overflow") {
                style.overflow_x = written[0];
                style.overflow_y = written.size() > 1 ? written[1] : written[0];
            } else if (written.size() != 1) {
                return; // a single axis takes a single keyword
            } else if (name == "overflow-x") {
                style.overflow_x = written[0];
            } else {
                style.overflow_y = written[0];
            }
            return;
        }
        if (name == "flex-direction") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "row"))
                style.flex_direction = FlexDirection::Row;
            else if (ascii_ci_equals(keyword, "row-reverse"))
                style.flex_direction = FlexDirection::RowReverse;
            else if (ascii_ci_equals(keyword, "column"))
                style.flex_direction = FlexDirection::Column;
            else if (ascii_ci_equals(keyword, "column-reverse"))
                style.flex_direction = FlexDirection::ColumnReverse;
            return;
        }
        if (name == "flex-wrap") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "nowrap"))
                style.flex_wrap = FlexWrap::NoWrap;
            else if (ascii_ci_equals(keyword, "wrap"))
                style.flex_wrap = FlexWrap::Wrap;
            else if (ascii_ci_equals(keyword, "wrap-reverse"))
                style.flex_wrap = FlexWrap::WrapReverse;
            return;
        }
        if (name == "flex-flow") {
            // A direction, a wrap, or both in either order.
            if (values.size() > 2)
                return;
            std::optional<FlexDirection> direction;
            std::optional<FlexWrap> wrap;
            for (ComponentValue const* value : values) {
                if (!value->is_token(Token::Type::Ident))
                    return;
                std::string_view const keyword = value->token().value;
                if (ascii_ci_equals(keyword, "row"))
                    direction = FlexDirection::Row;
                else if (ascii_ci_equals(keyword, "row-reverse"))
                    direction = FlexDirection::RowReverse;
                else if (ascii_ci_equals(keyword, "column"))
                    direction = FlexDirection::Column;
                else if (ascii_ci_equals(keyword, "column-reverse"))
                    direction = FlexDirection::ColumnReverse;
                else if (ascii_ci_equals(keyword, "nowrap"))
                    wrap = FlexWrap::NoWrap;
                else if (ascii_ci_equals(keyword, "wrap"))
                    wrap = FlexWrap::Wrap;
                else if (ascii_ci_equals(keyword, "wrap-reverse"))
                    wrap = FlexWrap::WrapReverse;
                else
                    return;
            }
            style.flex_direction = direction.value_or(FlexDirection::Row);
            style.flex_wrap = wrap.value_or(FlexWrap::NoWrap);
            return;
        }
        // The alignment properties and their shorthands (css-align-3).
        if (std::optional<AlignmentProperty> const property = alignment_property(name)) {
            if (std::optional<AlignmentWord> const word = parse_alignment(*property, values))
                set_alignment(style, *property, *word);
            return;
        }
        if (auto const shorthand = place_shorthand(name)) {
            if (auto const words = parse_place(*shorthand, values)) {
                set_alignment(style, shorthand->first, words->first);
                set_alignment(style, shorthand->second, words->second);
            }
            return;
        }
        auto const non_negative_number = [](ComponentValue const& value) -> std::optional<float> {
            if (!value.is_token(Token::Type::Number))
                return std::nullopt;
            double const number = value.token().numeric_value;
            if (number < 0)
                return std::nullopt;
            return static_cast<float>(number);
        };
        auto const flex_basis_of = [&](ComponentValue const& value) -> std::optional<LengthPercent> {
            // `content` sizes from what is inside the item and ignores the
            // main size property, which is what `auto` falls back to: with
            // no ratio and no cross size binding, that is max-content.
            if (is_ident(&value, "content"))
                return LengthPercent::content(LengthPercent::Kind::MaxContent);
            if (is_ident(&value, "min-content"))
                return LengthPercent::content(LengthPercent::Kind::MinContent);
            if (is_ident(&value, "max-content"))
                return LengthPercent::content(LengthPercent::Kind::MaxContent);
            if (is_ident(&value, "fit-content"))
                return LengthPercent::content(LengthPercent::Kind::FitContent);
            auto length = parse_length_percent(value, context, true);
            if (!length || (!length->is_auto() && length->kind != LengthPercent::Kind::Calc && length->value < 0))
                return std::nullopt;
            return length;
        };
        if (name == "flex-grow" || name == "flex-shrink") {
            if (values.size() != 1)
                return;
            if (std::optional<float> const number = non_negative_number(*values[0]))
                (name == "flex-grow" ? style.flex_grow : style.flex_shrink) = *number;
            return;
        }
        if (name == "flex-basis") {
            if (values.size() != 1)
                return;
            if (std::optional<LengthPercent> const basis = flex_basis_of(*values[0]))
                style.flex_basis = *basis;
            return;
        }
        if (name == "flex") {
            // none | auto | initial | <grow> <shrink>? <basis>?, in either
            // order — the shorthand settles all three: a number alone means
            // <number> 1 0, a basis alone means 1 1 <basis>.
            if (values.size() == 1 && values[0]->is_token(Token::Type::Ident)) {
                std::string_view const keyword = values[0]->token().value;
                if (ascii_ci_equals(keyword, "none")) {
                    style.flex_grow = 0;
                    style.flex_shrink = 0;
                    style.flex_basis = LengthPercent::auto_value();
                } else if (ascii_ci_equals(keyword, "auto") || ascii_ci_equals(keyword, "content")) {
                    style.flex_grow = 1;
                    style.flex_shrink = 1;
                    style.flex_basis = ascii_ci_equals(keyword, "content")
                        ? LengthPercent::content(LengthPercent::Kind::MaxContent)
                        : LengthPercent::auto_value();
                } else if (ascii_ci_equals(keyword, "initial")) {
                    style.flex_grow = 0;
                    style.flex_shrink = 1;
                    style.flex_basis = LengthPercent::auto_value();
                }
                return;
            }
            if (values.size() > 3)
                return;
            std::optional<float> grow;
            std::optional<float> shrink;
            std::optional<LengthPercent> basis;
            for (ComponentValue const* value : values) {
                if (value->is_token(Token::Type::Number)) {
                    std::optional<float> const number = non_negative_number(*value);
                    if (!number)
                        return;
                    if (!grow)
                        grow = number;
                    else if (!shrink)
                        shrink = number;
                    else if (!basis && *number == 0)
                        basis = LengthPercent::px(0); // a unitless zero after two factors
                    else
                        return;
                    continue;
                }
                if (basis)
                    return;
                basis = flex_basis_of(*value);
                if (!basis)
                    return;
            }
            if (!grow && !basis)
                return;
            style.flex_grow = grow.value_or(1.0f);
            style.flex_shrink = shrink.value_or(1.0f);
            style.flex_basis = basis.value_or(grow ? LengthPercent::px(0) : LengthPercent::auto_value());
            return;
        }
        if (name == "gap" || name == "row-gap" || name == "column-gap") {
            // A negative gutter is no value; a math function that comes
            // to one is a gutter of nothing (css-values-4 §10.12).
            auto const gap_of = [&](ComponentValue const& value) -> std::optional<LengthPercent> {
                if (is_ident(&value, "normal"))
                    return LengthPercent::px(0);
                auto length = parse_length_percent(value, context, false);
                if (!length)
                    return std::nullopt;
                if ((length->kind == LengthPercent::Kind::Px || length->kind == LengthPercent::Kind::Percent)
                    && length->value < 0) {
                    if (!value.is_function())
                        return std::nullopt;
                    length->value = 0;
                }
                return length;
            };
            if (name == "gap") {
                if (values.size() > 2)
                    return;
                ComponentValue const& column_value = *values[values.size() == 2 ? 1 : 0];
                std::optional<LengthPercent> const row = gap_of(*values[0]);
                std::optional<LengthPercent> const column = gap_of(column_value);
                if (!row || !column)
                    return;
                style.row_gap = *row;
                style.row_gap_normal = is_ident(values[0], "normal");
                style.column_gap = *column;
                style.column_gap_normal = is_ident(&column_value, "normal");
                return;
            }
            if (values.size() != 1)
                return;
            if (std::optional<LengthPercent> const gap = gap_of(*values[0])) {
                bool const row = name == "row-gap";
                (row ? style.row_gap : style.column_gap) = *gap;
                (row ? style.row_gap_normal : style.column_gap_normal) = is_ident(values[0], "normal");
            }
            return;
        }
        // --- Grid containers and items --------------------------------------
        auto const length_parser = [&](ComponentValue const& value) {
            return parse_length_percent(value, context, false);
        };
        if (name == "grid-template-columns" || name == "grid-template-rows") {
            std::optional<GridTrackList> list = parse_track_list(values, length_parser);
            if (!list)
                return;
            std::shared_ptr<GridTrackList const> shared;
            if (!list->empty())
                shared = std::make_shared<GridTrackList const>(std::move(*list));
            (name == "grid-template-columns" ? style.grid_template_columns : style.grid_template_rows)
                = std::move(shared);
            return;
        }
        if (name == "grid-template-areas") {
            std::optional<GridAreas> areas = parse_grid_template_areas(values);
            if (!areas)
                return;
            style.grid_template_areas
                = areas->rows == 0 ? nullptr : std::make_shared<GridAreas const>(std::move(*areas));
            return;
        }
        if (name == "grid-auto-columns" || name == "grid-auto-rows") {
            std::optional<std::vector<TrackSize>> sizes = parse_track_sizes(values, length_parser);
            if (!sizes)
                return;
            // A lone auto is the initial value.
            bool const plain_auto = sizes->size() == 1 && sizes->front().min.kind == TrackBreadth::Kind::Auto
                && sizes->front().max.kind == TrackBreadth::Kind::Auto && !sizes->front().fit_content;
            std::shared_ptr<std::vector<TrackSize> const> shared;
            if (!plain_auto)
                shared = std::make_shared<std::vector<TrackSize> const>(std::move(*sizes));
            (name == "grid-auto-columns" ? style.grid_auto_columns : style.grid_auto_rows) = std::move(shared);
            return;
        }
        if (name == "grid-auto-flow") {
            if (std::optional<GridAutoFlow> const flow = parse_grid_auto_flow(values))
                style.grid_auto_flow = *flow;
            return;
        }
        if (name == "grid-lanes-direction") {
            if (std::optional<GridLanesDirection> const direction = parse_grid_lanes_direction(values))
                style.grid_lanes_direction = *direction;
            return;
        }
        if (name == "grid-lanes-pack") {
            // normal | dense
            if (values.size() == 1 && is_ident(values[0], "normal"))
                style.grid_lanes_dense = false;
            else if (values.size() == 1 && is_ident(values[0], "dense"))
                style.grid_lanes_dense = true;
            return;
        }
        if (name == "flow-tolerance" || name == "fit-tolerance") {
            // normal | <length-percentage [0,∞]> | infinite
            if (values.size() != 1)
                return;
            FlowTolerance tolerance;
            if (is_ident(values[0], "normal")) {
                tolerance.kind = FlowTolerance::Kind::Normal;
            } else if (is_ident(values[0], "infinite")) {
                tolerance.kind = FlowTolerance::Kind::Infinite;
            } else {
                std::optional<LengthPercent> const length = parse_length_percent(*values[0], context, false);
                if (!length || length->value < 0 || length->percent < 0)
                    return;
                tolerance.kind = FlowTolerance::Kind::Length;
                tolerance.length = *length;
            }
            style.flow_tolerance = tolerance;
            return;
        }
        if (name == "grid-lanes") {
            std::optional<GridLanesShorthand> const parsed = parse_grid_lanes_shorthand(values, length_parser);
            if (!parsed)
                return;
            style.grid_template_columns = parsed->columns;
            style.grid_template_rows = parsed->rows;
            style.grid_template_areas = parsed->areas;
            style.grid_lanes_direction = parsed->direction;
            return;
        }
        if (name == "grid-template" || name == "grid") {
            std::optional<GridShorthand> const parsed = name == "grid"
                ? parse_grid_shorthand(values, length_parser)
                : parse_grid_template(values, length_parser);
            if (!parsed)
                return;
            style.grid_template_rows = parsed->rows;
            style.grid_template_columns = parsed->columns;
            style.grid_template_areas = parsed->areas;
            if (name == "grid") {
                style.grid_auto_flow = parsed->auto_flow;
                style.grid_auto_rows = parsed->auto_rows;
                style.grid_auto_columns = parsed->auto_columns;
            }
            return;
        }
        if (name == "grid-row-start" || name == "grid-row-end" || name == "grid-column-start"
            || name == "grid-column-end") {
            std::optional<GridLine> line = parse_grid_line(values);
            if (!line)
                return;
            if (name == "grid-row-start")
                style.grid_row_start = std::move(*line);
            else if (name == "grid-row-end")
                style.grid_row_end = std::move(*line);
            else if (name == "grid-column-start")
                style.grid_column_start = std::move(*line);
            else
                style.grid_column_end = std::move(*line);
            return;
        }
        if (name == "grid-row" || name == "grid-column") {
            std::optional<std::pair<GridLine, GridLine>> lines = parse_grid_line_pair(values);
            if (!lines)
                return;
            if (name == "grid-row") {
                style.grid_row_start = std::move(lines->first);
                style.grid_row_end = std::move(lines->second);
            } else {
                style.grid_column_start = std::move(lines->first);
                style.grid_column_end = std::move(lines->second);
            }
            return;
        }
        if (name == "grid-area") {
            std::optional<std::array<GridLine, 4>> lines = parse_grid_area(values);
            if (!lines)
                return;
            style.grid_row_start = std::move((*lines)[0]);
            style.grid_column_start = std::move((*lines)[1]);
            style.grid_row_end = std::move((*lines)[2]);
            style.grid_column_end = std::move((*lines)[3]);
            return;
        }
        // --- Tables -------------------------------------------------------
        if (name == "border-collapse") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "collapse"))
                style.border_collapse = BorderCollapse::Collapse;
            else if (ascii_ci_equals(keyword, "separate"))
                style.border_collapse = BorderCollapse::Separate;
            return;
        }
        if (name == "border-spacing") {
            // One or two lengths, never negative, never a percentage.
            if (values.empty() || values.size() > 2)
                return;
            std::optional<LengthPercent> const horizontal = parse_length_percent(*values[0], context, false, false);
            std::optional<LengthPercent> const vertical
                = values.size() == 2 ? parse_length_percent(*values[1], context, false, false) : horizontal;
            if (!horizontal || !vertical || horizontal->value < 0 || vertical->value < 0)
                return;
            style.border_spacing_horizontal = *horizontal;
            style.border_spacing_vertical = *vertical;
            return;
        }
        if (name == "caption-side") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "top"))
                style.caption_side = CaptionSide::Top;
            else if (ascii_ci_equals(keyword, "bottom"))
                style.caption_side = CaptionSide::Bottom;
            return;
        }
        if (name == "empty-cells") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "show"))
                style.empty_cells = EmptyCells::Show;
            else if (ascii_ci_equals(keyword, "hide"))
                style.empty_cells = EmptyCells::Hide;
            return;
        }
        if (name == "table-layout") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const keyword = values[0]->token().value;
            if (ascii_ci_equals(keyword, "auto"))
                style.table_layout = TableLayout::Auto;
            else if (ascii_ci_equals(keyword, "fixed"))
                style.table_layout = TableLayout::Fixed;
            return;
        }
        // css-multicol-1 §3: the column width, a non-negative length or
        // auto, and the count, a positive integer or auto. The shorthand
        // takes one or both in either order, an auto standing for whichever
        // it does not name.
        auto const column_width_of = [&](ComponentValue const& value) -> std::optional<std::optional<float>> {
            if (is_ident(&value, "auto"))
                return std::optional<float> {};
            std::optional<LengthPercent> const length = parse_length_percent(value, context, false, false);
            if (!length || length->kind != LengthPercent::Kind::Px)
                return std::nullopt;
            // A calculation clamps to the range; a plain negative is invalid.
            if (length->value < 0 && !value.is_function())
                return std::nullopt;
            return std::optional<float>(std::max(0.0f, length->value));
        };
        auto const column_count_of = [&](ComponentValue const& value) -> std::optional<int> {
            if (is_ident(&value, "auto"))
                return 0;
            if (value.is_token(Token::Type::Number)) {
                Token const& token = value.token();
                if (token.numeric_type != Token::NumericType::Integer || token.numeric_value < 1)
                    return std::nullopt;
                return static_cast<int>(std::min(token.numeric_value, 2147483647.0));
            }
            std::optional<double> const number = parse_number_value(value);
            if (!number)
                return std::nullopt;
            return static_cast<int>(std::clamp(std::round(*number), 1.0, 2147483647.0));
        };
        if (name == "column-width") {
            if (values.size() == 1)
                if (auto const width = column_width_of(*values[0]))
                    style.column_width = *width;
            return;
        }
        if (name == "column-count") {
            if (values.size() == 1)
                if (auto const count = column_count_of(*values[0]))
                    style.column_count = *count;
            return;
        }
        if (name == "columns") {
            if (values.empty() || values.size() > 2)
                return;
            std::optional<float> width;
            int count = 0;
            bool width_seen = false;
            bool count_seen = false;
            for (ComponentValue const* value : values) {
                if (is_ident(value, "auto"))
                    continue; // whichever is left over
                if (!count_seen) {
                    if (auto const parsed = column_count_of(*value)) {
                        count = *parsed;
                        count_seen = true;
                        continue;
                    }
                }
                if (!width_seen) {
                    if (auto const parsed = column_width_of(*value)) {
                        width = *parsed;
                        width_seen = true;
                        continue;
                    }
                }
                return;
            }
            style.column_width = width;
            style.column_count = count;
            return;
        }
        // §4 the column rule, read as a border is; its color is
        // currentColor until one is written.
        auto const rule_width_of = [&](ComponentValue const& value) -> std::optional<float> {
            if (std::optional<float> const width = parse_border_width(value, context))
                return width;
            if (value.is_function()) {
                std::optional<LengthPercent> const length = parse_length_percent(value, context, false, false);
                if (length && length->kind == LengthPercent::Kind::Px)
                    return std::max(0.0f, length->value);
            }
            return std::nullopt;
        };
        if (name == "column-rule-width") {
            if (values.size() == 1)
                if (std::optional<float> const width = rule_width_of(*values[0]))
                    style.column_rule.width = *width;
            return;
        }
        if (name == "column-rule-style") {
            if (values.size() == 1)
                if (std::optional<BorderStyle> const parsed = parse_border_style(*values[0]))
                    style.column_rule.style = *parsed;
            return;
        }
        if (name == "column-rule-color") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "currentcolor")) {
                style.column_rule.color = style.color;
                style.column_rule.current_color = true;
            } else if (std::optional<Color> const parsed = parse_color_component(*values[0], style.color)) {
                style.column_rule.color = *parsed;
                style.column_rule.current_color = false;
            }
            return;
        }
        if (name == "column-rule") {
            BorderSide rule { 3, BorderStyle::None, style.color, true };
            bool width_seen = false;
            bool style_seen = false;
            bool color_seen = false;
            for (ComponentValue const* value : values) {
                if (!style_seen) {
                    if (std::optional<BorderStyle> const parsed = parse_border_style(*value)) {
                        rule.style = *parsed;
                        style_seen = true;
                        continue;
                    }
                }
                if (!width_seen) {
                    if (std::optional<float> const width = rule_width_of(*value)) {
                        rule.width = *width;
                        width_seen = true;
                        continue;
                    }
                }
                if (!color_seen) {
                    if (is_ident(value, "currentcolor")) {
                        color_seen = true;
                        continue;
                    }
                    if (std::optional<Color> const parsed = parse_color_component(*value, style.color)) {
                        rule.color = *parsed;
                        rule.current_color = false;
                        color_seen = true;
                        continue;
                    }
                }
                return;
            }
            if (values.empty())
                return;
            style.column_rule = rule;
            return;
        }
        if (name == "column-span") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "all"))
                style.column_span_all = true;
            else if (is_ident(values[0], "none"))
                style.column_span_all = false;
            return;
        }
        if (name == "column-fill") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "balance"))
                style.column_fill = ComputedStyle::ColumnFill::Balance;
            else if (is_ident(values[0], "auto"))
                style.column_fill = ComputedStyle::ColumnFill::Auto;
            else if (is_ident(values[0], "balance-all"))
                style.column_fill = ComputedStyle::ColumnFill::BalanceAll;
            return;
        }
        // css-break-3 §3.1: the breaks between boxes and inside them; the
        // page-break-* names of CSS 2 are legacy shorthands of the same
        // (§3.4), `always` there being `page`.
        if (name == "break-before" || name == "break-after" || name == "page-break-before"
            || name == "page-break-after" || name == "-webkit-column-break-before"
            || name == "-webkit-column-break-after") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            using B = ComputedStyle::BreakBetween;
            std::string_view const word = values[0]->token().value;
            bool const legacy = name.starts_with("page-break");
            bool const webkit = name.starts_with("-webkit");
            static constexpr std::pair<std::string_view, B> modern[] = { { "auto", B::Auto }, { "avoid", B::Avoid },
                { "avoid-page", B::AvoidPage }, { "avoid-column", B::AvoidColumn }, { "avoid-region", B::AvoidRegion },
                { "page", B::Page }, { "left", B::Left }, { "right", B::Right }, { "recto", B::Recto },
                { "verso", B::Verso }, { "column", B::Column }, { "region", B::Region }, { "always", B::Always },
                { "all", B::All } };
            static constexpr std::pair<std::string_view, B> old[] = { { "auto", B::Auto }, { "avoid", B::Avoid },
                { "always", B::Page }, { "left", B::Left }, { "right", B::Right } };
            static constexpr std::pair<std::string_view, B> column_old[] = { { "auto", B::Auto },
                { "avoid", B::AvoidColumn }, { "always", B::Column } };
            std::optional<B> found;
            auto const look = [&](auto const& table) {
                for (auto const& [keyword, value] : table)
                    if (ascii_ci_equals(word, keyword))
                        found = value;
            };
            if (legacy)
                look(old);
            else if (webkit)
                look(column_old);
            else
                look(modern);
            if (!found)
                return;
            (name.ends_with("before") ? style.break_before : style.break_after) = *found;
            return;
        }
        if (name == "break-inside" || name == "page-break-inside" || name == "-webkit-column-break-inside") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            using B = ComputedStyle::BreakInside;
            std::string_view const word = values[0]->token().value;
            if (ascii_ci_equals(word, "auto"))
                style.break_inside = B::Auto;
            else if (ascii_ci_equals(word, "avoid"))
                style.break_inside = name == "-webkit-column-break-inside" ? B::AvoidColumn : B::Avoid;
            else if (name != "break-inside")
                return;
            else if (ascii_ci_equals(word, "avoid-page"))
                style.break_inside = B::AvoidPage;
            else if (ascii_ci_equals(word, "avoid-column"))
                style.break_inside = B::AvoidColumn;
            else if (ascii_ci_equals(word, "avoid-region"))
                style.break_inside = B::AvoidRegion;
            return;
        }
        if (name == "color-scheme") {
            // (Its used scheme was settled before the colors: cascade_declared.)
            if (std::optional<ComputedStyle::ColorScheme> const scheme = parse_color_scheme(values))
                style.color_scheme = *scheme;
            return;
        }
        if (name == "orphans" || name == "widows") {
            if (values.size() != 1)
                return;
            std::optional<int> count;
            if (values[0]->is_token(Token::Type::Number)) {
                Token const& token = values[0]->token();
                if (token.numeric_type == Token::NumericType::Integer && token.numeric_value >= 1)
                    count = static_cast<int>(std::min(token.numeric_value, 2147483647.0));
            } else if (std::optional<double> const number = parse_number_value(*values[0])) {
                count = static_cast<int>(std::clamp(std::round(*number), 1.0, 2147483647.0));
            }
            if (count)
                (name == "orphans" ? style.orphans : style.widows) = *count;
            return;
        }
        if (name == "box-decoration-break" || name == "-webkit-box-decoration-break") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "clone"))
                style.box_decoration_clone = true;
            else if (is_ident(values[0], "slice"))
                style.box_decoration_clone = false;
            return;
        }
        // The legacy box's orientation, and the line clamp in both spellings
        // (css-overflow-4 §6): `none` or a positive integer; the standard
        // shorthand may name its block-ellipsis after the count, which is
        // the ellipsis either way here.
        if (name == "-webkit-box-orient") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Ident))
                return;
            std::string_view const orient = values[0]->token().value;
            if (ascii_ci_equals(orient, "vertical") || ascii_ci_equals(orient, "block-axis"))
                style.webkit_box_vertical = true;
            else if (ascii_ci_equals(orient, "horizontal") || ascii_ci_equals(orient, "inline-axis"))
                style.webkit_box_vertical = false;
            return;
        }
        if (name == "order") {
            if (values.size() != 1 || !values[0]->is_token(Token::Type::Number))
                return;
            // An integer past what is kept is the nearest one that is (css-values-4 §5.1).
            double const number = values[0]->token().numeric_value;
            if (number != std::trunc(number))
                return;
            style.order = static_cast<int>(std::clamp(number, -2147483648.0, 2147483647.0));
            return;
        }
        if (name == "color") {
            (void)one_color(style.color);
            return;
        }
        if (name == "background-color") {
            if (one_color(style.background_color))
                style.background_color_current = values.size() == 1 && is_ident(values[0], "currentcolor");
            return;
        }
        // --- Backgrounds: one value per layer, comma-separated ------------------
        if (name == "background-image") {
            std::vector<BackgroundImage> images;
            for (std::vector<ComponentValue const*> const& layer : split_commas(values)) {
                if (layer.size() != 1)
                    return;
                std::optional<BackgroundImage> image = parse_background_image(*layer[0], context, style.color, base);
                if (!image)
                    return;
                images.push_back(std::move(*image));
            }
            style.background_images = all_none(images)
                ? nullptr
                : std::make_shared<std::vector<BackgroundImage> const>(std::move(images));
            return;
        }
        if (name == "background-repeat") {
            std::vector<BackgroundRepeatPair> repeats;
            for (std::vector<ComponentValue const*> const& layer : split_commas(values)) {
                std::size_t taken = 0;
                std::optional<BackgroundRepeatPair> const repeat = parse_background_repeat(layer, 0, taken);
                if (!repeat || taken != layer.size())
                    return;
                repeats.push_back(*repeat);
            }
            style.background_repeats = std::make_shared<std::vector<BackgroundRepeatPair> const>(std::move(repeats));
            return;
        }
        if (name == "background-position") {
            std::vector<BackgroundPosition> positions;
            for (std::vector<ComponentValue const*> const& layer : split_commas(values)) {
                std::size_t taken = 0;
                std::optional<BackgroundPosition> const position
                    = parse_background_position(layer, 0, context, taken);
                if (!position || taken != layer.size())
                    return;
                positions.push_back(*position);
            }
            style.background_positions
                = std::make_shared<std::vector<BackgroundPosition> const>(std::move(positions));
            return;
        }
        if (name == "background-size") {
            std::vector<BackgroundSize> sizes;
            for (std::vector<ComponentValue const*> const& layer : split_commas(values)) {
                std::size_t taken = 0;
                std::optional<BackgroundSize> const size = parse_background_size(layer, 0, context, taken);
                if (!size || taken != layer.size())
                    return;
                sizes.push_back(*size);
            }
            style.background_sizes = std::make_shared<std::vector<BackgroundSize> const>(std::move(sizes));
            return;
        }
        if (name == "background-attachment") {
            std::vector<BackgroundAttachment> list;
            for (std::vector<ComponentValue const*> const& layer : split_commas(values)) {
                std::optional<BackgroundAttachment> const how = layer.size() == 1 ? parse_background_attachment(layer[0]) : std::nullopt;
                if (!how)
                    return;
                list.push_back(*how);
            }
            style.background_attachments = std::make_shared<std::vector<BackgroundAttachment> const>(std::move(list));
            return;
        }
        if (name == "background-origin" || name == "background-clip") {
            std::vector<BackgroundBox> boxes;
            for (std::vector<ComponentValue const*> const& layer : split_commas(values)) {
                if (layer.size() != 1)
                    return;
                std::optional<BackgroundBox> const box = name == "background-clip" && is_ident(layer[0], "text")
                    ? std::optional(BackgroundBox::Text)
                    : parse_background_box(*layer[0]);
                if (!box)
                    return;
                boxes.push_back(*box);
            }
            auto shared = std::make_shared<std::vector<BackgroundBox> const>(std::move(boxes));
            (name == "background-origin" ? style.background_origins : style.background_clips) = std::move(shared);
            return;
        }
        // --- Masks (css-masking-1 §6): one value per layer, as backgrounds --------
        if (name.starts_with("mask") || name.starts_with("-webkit-mask")) {
            bool const webkit = name.starts_with("-webkit-");
            std::string_view const bare = std::string_view(name).substr(webkit ? 8 : 0);
            // One list of the property's values, a layer at a time, each layer
            // read whole by `one` or the declaration is not taken.
            auto const each_layer = [&](auto&& one, auto& list) {
                std::remove_reference_t<decltype(list)> parsed;
                for (std::vector<ComponentValue const*> const& layer : split_commas(values)) {
                    auto value = one(layer);
                    if (!value)
                        return false;
                    parsed.push_back(std::move(*value));
                }
                if (parsed.empty())
                    return false;
                list = std::move(parsed);
                return true;
            };
            auto const single = [](auto parse) {
                return [parse](std::vector<ComponentValue const*> const& layer) -> decltype(parse(*layer[0])) {
                    if (layer.size() != 1)
                        return std::nullopt;
                    return parse(*layer[0]);
                };
            };
            // Each longhand replaces its own list in a copy of the layers.
            Masks edited;
            if (style.mask)
                edited = *style.mask;
            bool taken = false;
            if (bare == "mask-image") {
                taken = each_layer(single([&](ComponentValue const& value) {
                    return parse_mask_image(value, context, style.color, base);
                }),
                    edited.images);
            } else if (bare == "mask-mode" && !webkit) {
                taken = each_layer(single(parse_mask_mode), edited.modes);
            } else if (bare == "mask-repeat") {
                taken = each_layer(
                    [](std::vector<ComponentValue const*> const& layer) -> std::optional<BackgroundRepeatPair> {
                        std::size_t used = 0;
                        std::optional<BackgroundRepeatPair> repeat = parse_background_repeat(layer, 0, used);
                        return repeat && used == layer.size() ? repeat : std::nullopt;
                    },
                    edited.repeats);
            } else if (bare == "mask-position") {
                taken = each_layer(
                    [&](std::vector<ComponentValue const*> const& layer) -> std::optional<BackgroundPosition> {
                        std::size_t used = 0;
                        std::optional<BackgroundPosition> position = parse_background_position(layer, 0, context, used);
                        return position && used == layer.size() ? position : std::nullopt;
                    },
                    edited.positions);
            } else if (bare == "mask-size") {
                taken = each_layer(
                    [&](std::vector<ComponentValue const*> const& layer) -> std::optional<BackgroundSize> {
                        std::size_t used = 0;
                        std::optional<BackgroundSize> size = parse_background_size(layer, 0, context, used);
                        return size && used == layer.size() ? size : std::nullopt;
                    },
                    edited.sizes);
            } else if (bare == "mask-origin") {
                taken = each_layer(single([webkit](ComponentValue const& value) { return parse_mask_box(value, webkit); }),
                    edited.origins);
            } else if (bare == "mask-clip") {
                taken = each_layer(single([webkit](ComponentValue const& value) -> std::optional<MaskBox> {
                    if (is_ident(&value, "no-clip"))
                        return MaskBox::NoClip;
                    return parse_mask_box(value, webkit);
                }),
                    edited.clips);
            } else if (bare == "mask-composite") {
                taken = each_layer(
                    single([webkit](ComponentValue const& value) { return parse_mask_composite(value, webkit); }),
                    edited.composites);
            } else if (bare == "mask") {
                // Every layer's parts in any order (css-masking-1 §6.11): the
                // reference, a position with a size after a slash, the repeat,
                // one box for both origin and clip or the origin then the clip
                // (no-clip among them is the clip), the operator, the mode. The
                // shorthand resets what it does not set.
                Masks whole;
                whole.images.clear();
                whole.modes.clear();
                whole.repeats.clear();
                whole.positions.clear();
                whole.sizes.clear();
                whole.origins.clear();
                whole.clips.clear();
                whole.composites.clear();
                for (std::vector<ComponentValue const*> const& layer : split_commas(values)) {
                    std::optional<BackgroundImage> image;
                    std::optional<BackgroundRepeatPair> repeat;
                    std::optional<BackgroundPosition> position;
                    std::optional<BackgroundSize> size;
                    std::optional<MaskBox> origin;
                    std::optional<MaskBox> clip;
                    std::optional<MaskComposite> composite;
                    std::optional<MaskMode> mode;
                    std::size_t i = 0;
                    while (i < layer.size()) {
                        ComponentValue const& value = *layer[i];
                        std::size_t used = 0;
                        if (value.is_token(Token::Type::Delim) && value.token().delim == U'/') {
                            if (!position || size)
                                return;
                            size = parse_background_size(layer, i + 1, context, used);
                            if (!size || used == 0)
                                return;
                            i += 1 + used;
                            continue;
                        }
                        if (!repeat) {
                            if ((repeat = parse_background_repeat(layer, i, used))) {
                                i += used;
                                continue;
                            }
                        }
                        if (is_ident(&value, "no-clip")) {
                            if (clip)
                                return;
                            clip = MaskBox::NoClip;
                            ++i;
                            continue;
                        }
                        if (std::optional<MaskBox> const box = parse_mask_box(value, webkit)) {
                            if (!origin)
                                origin = box;
                            else if (!clip)
                                clip = box;
                            else
                                return;
                            ++i;
                            continue;
                        }
                        if (!composite) {
                            if ((composite = parse_mask_composite(value, webkit))) {
                                ++i;
                                continue;
                            }
                        }
                        if (!mode && !webkit) {
                            if ((mode = parse_mask_mode(value))) {
                                ++i;
                                continue;
                            }
                        }
                        if (!image) {
                            if ((image = parse_mask_image(value, context, style.color, base))) {
                                ++i;
                                continue;
                            }
                        }
                        if (!position) {
                            if ((position = parse_background_position(layer, i, context, used))) {
                                i += used;
                                continue;
                            }
                        }
                        return;
                    }
                    if (layer.empty())
                        return;
                    // One box alone sets both; with no-clip it is the origin.
                    if (origin && !clip)
                        clip = origin;
                    whole.images.push_back(image.value_or(BackgroundImage {}));
                    whole.modes.push_back(mode.value_or(MaskMode::MatchSource));
                    whole.repeats.push_back(repeat.value_or(BackgroundRepeatPair {}));
                    whole.positions.push_back(position.value_or(BackgroundPosition {}));
                    whole.sizes.push_back(size.value_or(BackgroundSize {}));
                    whole.origins.push_back(origin.value_or(MaskBox::BorderBox));
                    whole.clips.push_back(clip.value_or(MaskBox::BorderBox));
                    whole.composites.push_back(composite.value_or(MaskComposite::Add));
                }
                if (whole.images.empty())
                    return;
                edited = std::move(whole);
                taken = true;
            }
            if (taken)
                style.mask = std::make_shared<Masks const>(std::move(edited));
            return;
        }
        if (name == "background") {
            // Every layer's parts in any order: an image, a position (with a
            // size after a slash), the repeat, the boxes (one for both, or
            // origin then clip), an attachment (passed over), and in the
            // last layer the color. The shorthand resets what it does not set.
            std::vector<BackgroundImage> images;
            std::vector<BackgroundRepeatPair> repeats;
            std::vector<BackgroundPosition> positions;
            std::vector<BackgroundSize> sizes;
            std::vector<BackgroundBox> origins;
            std::vector<BackgroundBox> clips;
            std::vector<BackgroundAttachment> attachments;
            Color color = Color::rgba(0, 0, 0, 0);
            std::vector<std::vector<ComponentValue const*>> const layers = split_commas(values);
            for (std::size_t l = 0; l < layers.size(); ++l) {
                std::vector<ComponentValue const*> const& layer = layers[l];
                BackgroundImage image;
                BackgroundRepeatPair repeat;
                BackgroundPosition position;
                BackgroundSize size;
                std::optional<BackgroundBox> origin;
                std::optional<BackgroundBox> clip;
                std::optional<BackgroundAttachment> attachment;
                bool seen_image = false;
                bool seen_position = false;
                bool seen_repeat = false;
                bool seen_color = false;
                std::size_t i = 0;
                while (i < layer.size()) {
                    ComponentValue const& value = *layer[i];
                    std::size_t taken = 0;
                    if (value.is_token(Token::Type::Delim) && value.token().delim == U'/') {
                        if (!seen_position)
                            return;
                        std::optional<BackgroundSize> const parsed
                            = parse_background_size(layer, i + 1, context, taken);
                        if (!parsed || taken == 0)
                            return;
                        size = *parsed;
                        i += 1 + taken;
                        continue;
                    }
                    if (std::optional<BackgroundAttachment> const how = parse_background_attachment(&value)) {
                        if (attachment)
                            return;
                        attachment = how;
                        ++i;
                        continue;
                    }
                    if (!seen_repeat) {
                        if (std::optional<BackgroundRepeatPair> const parsed = parse_background_repeat(layer, i, taken)) {
                            repeat = *parsed;
                            seen_repeat = true;
                            i += taken;
                            continue;
                        }
                    }
                    if (std::optional<BackgroundBox> const box = parse_background_box(value)) {
                        if (!origin) {
                            origin = box;
                            clip = box;
                        } else {
                            clip = box;
                        }
                        ++i;
                        continue;
                    }
                    if (is_ident(&value, "text")) {
                        clip = BackgroundBox::Text;
                        ++i;
                        continue;
                    }
                    if (!seen_image) {
                        if (std::optional<BackgroundImage> parsed
                            = parse_background_image(value, context, style.color, base)) {
                            image = std::move(*parsed);
                            seen_image = true;
                            ++i;
                            continue;
                        }
                    }
                    if (!seen_position) {
                        if (std::optional<BackgroundPosition> const parsed
                            = parse_background_position(layer, i, context, taken)) {
                            position = *parsed;
                            seen_position = true;
                            i += taken;
                            continue;
                        }
                    }
                    if (!seen_color) {
                        if (std::optional<Color> const parsed = parse_color_component(value, style.color)) {
                            if (l + 1 != layers.size())
                                return; // a color belongs to the last layer alone
                            color = *parsed;
                            seen_color = true;
                            ++i;
                            continue;
                        }
                    }
                    return;
                }
                images.push_back(std::move(image));
                repeats.push_back(repeat);
                positions.push_back(position);
                sizes.push_back(size);
                origins.push_back(origin.value_or(BackgroundBox::PaddingBox));
                clips.push_back(clip.value_or(BackgroundBox::BorderBox));
                attachments.push_back(attachment.value_or(BackgroundAttachment::Scroll));
            }
            style.background_attachments = std::all_of(attachments.begin(), attachments.end(), [](BackgroundAttachment how) { return how == BackgroundAttachment::Scroll; })
                ? nullptr
                : std::make_shared<std::vector<BackgroundAttachment> const>(std::move(attachments));
            style.background_color = color;
            style.background_images = all_none(images)
                ? nullptr
                : std::make_shared<std::vector<BackgroundImage> const>(std::move(images));
            style.background_repeats = std::make_shared<std::vector<BackgroundRepeatPair> const>(std::move(repeats));
            style.background_positions
                = std::make_shared<std::vector<BackgroundPosition> const>(std::move(positions));
            style.background_sizes = std::make_shared<std::vector<BackgroundSize> const>(std::move(sizes));
            style.background_origins = std::make_shared<std::vector<BackgroundBox> const>(std::move(origins));
            style.background_clips = std::make_shared<std::vector<BackgroundBox> const>(std::move(clips));
            style.background_blends.reset();
            return;
        }
        if (name == "width" || name == "height" || name == "min-width" || name == "min-height"
            || name == "max-width" || name == "max-height") {
            // A size is never negative: such a declaration is invalid and
            // leaves the property as it was. none is a maximum's auto.
            LengthPercent& target = name == "width" ? style.width
                : name == "height"                  ? style.height
                : name == "min-width"               ? style.min_width
                : name == "min-height"              ? style.min_height
                : name == "max-width"               ? style.max_width
                                                    : style.max_height;
            bool const maximum = name == "max-width" || name == "max-height";
            if (maximum && values.size() == 1 && is_ident(values[0], "none")) {
                target = LengthPercent::auto_value();
                return;
            }
            // The content-based keywords of css-sizing-3 §5.
            if (values.size() == 1) {
                if (is_ident(values[0], "min-content")) {
                    target = LengthPercent::content(LengthPercent::Kind::MinContent);
                    return;
                }
                if (is_ident(values[0], "max-content")) {
                    target = LengthPercent::content(LengthPercent::Kind::MaxContent);
                    return;
                }
                if (is_ident(values[0], "fit-content")) {
                    target = LengthPercent::content(LengthPercent::Kind::FitContent);
                    return;
                }
            }
            // Judged before it is written: a rejected value leaves the
            // style untouched to the byte, which the support probe reads.
            if (values.size() != 1)
                return;
            std::optional<LengthPercent> const length = parse_length_percent(*values[0], context, !maximum);
            if (!length || (!length->is_auto() && length->kind != LengthPercent::Kind::Calc && length->value < 0))
                return;
            target = *length;
            return;
        }
        if (name == "margin") {
            four_lengths(style.margin_top, style.margin_right, style.margin_bottom,
                style.margin_left, true);
            return;
        }
        if (name == "margin-top") {
            one_length(style.margin_top, true);
            return;
        }
        if (name == "margin-right") {
            one_length(style.margin_right, true);
            return;
        }
        if (name == "margin-bottom") {
            one_length(style.margin_bottom, true);
            return;
        }
        if (name == "margin-left") {
            one_length(style.margin_left, true);
            return;
        }
        if (name == "padding") {
            four_lengths(style.padding_top, style.padding_right, style.padding_bottom,
                style.padding_left, false);
            return;
        }
        if (name == "padding-top") {
            one_length(style.padding_top, false);
            return;
        }
        if (name == "padding-right") {
            one_length(style.padding_right, false);
            return;
        }
        if (name == "padding-bottom") {
            one_length(style.padding_bottom, false);
            return;
        }
        if (name == "padding-left") {
            one_length(style.padding_left, false);
            return;
        }
        if (name == "font-size")
            return; // handled in the first pass
        if (name == "font-weight") {
            if (values.size() != 1)
                return;
            ComponentValue const& value = *values[0];
            if (value.is_token(Token::Type::Number)) {
                double const number = value.token().numeric_value;
                if (number >= 1 && number <= 1000)
                    style.font_weight = static_cast<int>(number);
                return;
            }
            if (is_ident(&value, "normal"))
                style.font_weight = 400;
            else if (is_ident(&value, "bold"))
                style.font_weight = 700;
            else if (is_ident(&value, "bolder") || is_ident(&value, "lighter"))
                style.font_weight = relative_weight(is_ident(&value, "bolder"));
            return;
        }
        if (name == "font") {
            // The shorthand: [style || variant || weight] size [/ line-height]
            // family. The size went first (apply_font_size); the rest resets
            // to normal and takes what is written, all or nothing.
            std::optional<FontShorthand> const parts = split_font_shorthand(values);
            if (!parts)
                return;
            std::shared_ptr<std::vector<std::string>> families = parse_family_list(parts->family);
            if (!families)
                return;
            FontStyle font_style = FontStyle::Normal;
            int weight = 400;
            int stretch = 100;
            bool small_caps = false;
            for (ComponentValue const* value : parts->before) {
                if (is_ident(value, "small-caps"))
                    small_caps = true;
                else if (std::optional<int> const percent = value->is_token(Token::Type::Ident) && !is_ident(value, "normal")
                             ? css::font_stretch_percent_of(*value)
                             : std::nullopt)
                    stretch = *percent; // <font-width-css3>: the keywords only
                else if (is_ident(value, "italic"))
                    font_style = FontStyle::Italic;
                else if (is_ident(value, "oblique"))
                    font_style = FontStyle::Oblique;
                else if (is_ident(value, "bold"))
                    weight = 700;
                else if (is_ident(value, "bolder") || is_ident(value, "lighter"))
                    weight = relative_weight(is_ident(value, "bolder"));
                else if (value->is_token(Token::Type::Number)
                    && value->token().numeric_value >= 1 && value->token().numeric_value <= 1000)
                    weight = static_cast<int>(value->token().numeric_value);
                else if (!is_ident(value, "normal"))
                    return;
            }
            LineHeight line_height;
            if (ComponentValue const* const height = parts->line_height) {
                if (is_ident(height, "normal")) {
                    line_height = LineHeight {};
                } else if (height->is_token(Token::Type::Number)) {
                    if (height->token().numeric_value < 0)
                        return;
                    line_height = LineHeight { LineHeight::Kind::Number,
                        static_cast<float>(height->token().numeric_value) };
                } else if (auto length = parse_length_percent(*height, context, false)) {
                    line_height = LineHeight { LineHeight::Kind::Px,
                        length->kind == LengthPercent::Kind::Percent
                            ? style.font_size * length->value / 100.0f
                            : length->value };
                } else {
                    return;
                }
            }
            style.font_style = font_style;
            style.font_weight = weight;
            style.line_height = line_height;
            style.font_family = std::move(families);
            style.font_stretch = stretch;
            // Of font-variant, only CSS 2's small-caps can be written in the
            // shorthand; the rest of it, and what the shorthand cannot set,
            // it resets (css-fonts-4 §2.7).
            style.font_variant = FontVariant {};
            if (small_caps)
                style.font_variant.caps = FontVariantCaps::SmallCaps;
            style.font_feature_settings = nullptr;
            style.font_variation_settings = nullptr;
            style.font_kerning = FontKerning::Auto;
            style.font_language_override.clear();
            return;
        }
        if (name == "font-family") {
            if (std::shared_ptr<std::vector<std::string>> families = parse_family_list(values))
                style.font_family = std::move(families);
            return;
        }
        if (name == "font-stretch") {
            // A keyword from ultra-condensed to ultra-expanded, or a percentage.
            if (values.size() != 1)
                return;
            ComponentValue const& value = *values[0];
            if (value.is_token(Token::Type::Percentage)) {
                double const percent = value.token().numeric_value;
                if (percent >= 0)
                    style.font_stretch = static_cast<int>(std::min(percent, 1000.0));
                return;
            }
            if (std::optional<int> const percent = css::font_stretch_percent_of(value))
                style.font_stretch = *percent;
            return;
        }
        if (name == "font-style") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "normal"))
                style.font_style = FontStyle::Normal;
            else if (is_ident(values[0], "italic"))
                style.font_style = FontStyle::Italic;
            else if (is_ident(values[0], "oblique"))
                style.font_style = FontStyle::Oblique;
            return;
        }
        if (name == "line-height") {
            if (values.size() != 1)
                return;
            ComponentValue const& value = *values[0];
            if (is_ident(&value, "normal")) {
                style.line_height = { LineHeight::Kind::Normal, 0 };
                return;
            }
            if (value.is_token(Token::Type::Number)) {
                style.line_height = { LineHeight::Kind::Number,
                    static_cast<float>(value.token().numeric_value) };
                return;
            }
            if (value.is_token(Token::Type::Percentage)) {
                style.line_height = { LineHeight::Kind::Px,
                    style.font_size * static_cast<float>(value.token().numeric_value) / 100.0f };
                return;
            }
            // The property's own `lh` is the parent's.
            LengthContext above = context;
            above.line = outer_line;
            above.line_font_size = outer_line_font_size;
            std::optional<LengthPercent> const length = parse_length_percent(value, above, false);
            if (!length)
                return;
            float const height = length->kind == LengthPercent::Kind::Math ? resolve_expression(length->expression, style.font_size)
                : length->kind == LengthPercent::Kind::Calc                ? length->value + style.font_size * length->percent / 100.0f
                : length->kind == LengthPercent::Kind::Percent             ? style.font_size * length->value / 100.0f
                                                                           : length->value;
            if (height >= 0 || value.is_function())
                style.line_height = { LineHeight::Kind::Px, std::max(0.0f, height) };
            return;
        }
        // The spacing pair: `normal` asks for no extra room, anything else
        // is a length. Neither takes a percentage or a bare number.
        if (name == "letter-spacing" || name == "word-spacing") {
            if (values.size() != 1)
                return;
            float spacing = 0;
            if (!is_ident(values[0], "normal")) {
                std::optional<LengthPercent> const length
                    = parse_length_percent(*values[0], context, false, false);
                if (!length || length->kind != LengthPercent::Kind::Px)
                    return;
                spacing = length->value;
            }
            if (name == "letter-spacing")
                style.letter_spacing = spacing;
            else
                style.word_spacing = spacing;
            return;
        }
        if (name == "text-indent") {
            // css-text-3's `each-line` and `hanging` are not written, and a
            // keyword beside the length drops the declaration.
            if (values.size() != 1)
                return;
            if (std::optional<LengthPercent> const length
                = parse_length_percent(*values[0], context, false))
                style.text_indent = *length;
            return;
        }
        if (name == "text-align") {
            if (values.size() != 1)
                return;
            // The shorthand sets both longhands: every value but
            // `justify-all` leaves the last line to `text-align-last: auto`,
            // and a `text-align-last` declared after this one still wins.
            // `match-parent` needs a direction to resolve start and end
            // against, so it is not read.
            bool blocks = false;
            if (is_ident(values[0], "start"))
                style.text_align = TextAlign::Start;
            else if (is_ident(values[0], "-webkit-left") || is_ident(values[0], "-webkit-right")
                || is_ident(values[0], "-webkit-center")) {
                // The lines as left, right or center, and the block-level
                // boxes inside with them.
                style.text_align = is_ident(values[0], "-webkit-left") ? TextAlign::Left
                    : is_ident(values[0], "-webkit-right")             ? TextAlign::Right
                                                                       : TextAlign::Center;
                blocks = true;
            } else if (is_ident(values[0], "end"))
                style.text_align = TextAlign::End;
            else if (is_ident(values[0], "match-parent"))
                style.text_align = TextAlign::MatchParent;
            else if (is_ident(values[0], "left"))
                style.text_align = TextAlign::Left;
            else if (is_ident(values[0], "right"))
                style.text_align = TextAlign::Right;
            else if (is_ident(values[0], "center"))
                style.text_align = TextAlign::Center;
            else if (is_ident(values[0], "justify"))
                style.text_align = TextAlign::Justify;
            else if (is_ident(values[0], "justify-all")) {
                style.text_align = TextAlign::Justify;
                style.text_align_last = TextAlignLast::Justify;
                return;
            } else
                return;
            style.text_align_blocks = blocks;
            style.text_align_last = TextAlignLast::Auto;
            return;
        }
        if (name == "direction") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "ltr"))
                style.direction = Direction::Ltr;
            else if (is_ident(values[0], "rtl"))
                style.direction = Direction::Rtl;
            return;
        }
        if (name == "writing-mode") {
            if (values.size() != 1)
                return;
            // The SVG 1.1 names are aliases the specification keeps
            // (css-writing-modes-4 §3.1): `tb` and `tb-rl` are vertical-rl,
            // and the others all name the horizontal mode.
            if (is_ident(values[0], "horizontal-tb") || is_ident(values[0], "lr")
                || is_ident(values[0], "lr-tb") || is_ident(values[0], "rl")
                || is_ident(values[0], "rl-tb"))
                style.writing_mode = WritingMode::HorizontalTb;
            else if (is_ident(values[0], "vertical-rl") || is_ident(values[0], "tb")
                || is_ident(values[0], "tb-rl"))
                style.writing_mode = WritingMode::VerticalRl;
            else if (is_ident(values[0], "vertical-lr"))
                style.writing_mode = WritingMode::VerticalLr;
            else if (is_ident(values[0], "sideways-rl"))
                style.writing_mode = WritingMode::SidewaysRl;
            else if (is_ident(values[0], "sideways-lr"))
                style.writing_mode = WritingMode::SidewaysLr;
            return;
        }
        if (name == "text-orientation") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "mixed"))
                style.text_orientation = TextOrientation::Mixed;
            else if (is_ident(values[0], "upright"))
                style.text_orientation = TextOrientation::Upright;
            else if (is_ident(values[0], "sideways") || is_ident(values[0], "sideways-right"))
                style.text_orientation = TextOrientation::Sideways;
            return;
        }
        if (name == "unicode-bidi") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "normal"))
                style.unicode_bidi = UnicodeBidi::Normal;
            else if (is_ident(values[0], "embed"))
                style.unicode_bidi = UnicodeBidi::Embed;
            else if (is_ident(values[0], "isolate"))
                style.unicode_bidi = UnicodeBidi::Isolate;
            else if (is_ident(values[0], "bidi-override"))
                style.unicode_bidi = UnicodeBidi::BidiOverride;
            else if (is_ident(values[0], "isolate-override"))
                style.unicode_bidi = UnicodeBidi::IsolateOverride;
            else if (is_ident(values[0], "plaintext"))
                style.unicode_bidi = UnicodeBidi::Plaintext;
            return;
        }
        if (name == "text-justify") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "auto"))
                style.text_justify = TextJustify::Auto;
            else if (is_ident(values[0], "none"))
                style.text_justify = TextJustify::None;
            else if (is_ident(values[0], "inter-word"))
                style.text_justify = TextJustify::InterWord;
            else if (is_ident(values[0], "inter-character") || is_ident(values[0], "distribute"))
                style.text_justify = TextJustify::InterCharacter;
            return;
        }
        if (name == "text-align-last") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "auto"))
                style.text_align_last = TextAlignLast::Auto;
            else if (is_ident(values[0], "start"))
                style.text_align_last = TextAlignLast::Start;
            else if (is_ident(values[0], "end"))
                style.text_align_last = TextAlignLast::End;
            else if (is_ident(values[0], "match-parent"))
                style.text_align_last = TextAlignLast::MatchParent;
            else if (is_ident(values[0], "left"))
                style.text_align_last = TextAlignLast::Left;
            else if (is_ident(values[0], "right"))
                style.text_align_last = TextAlignLast::Right;
            else if (is_ident(values[0], "center"))
                style.text_align_last = TextAlignLast::Center;
            else if (is_ident(values[0], "justify"))
                style.text_align_last = TextAlignLast::Justify;
            return;
        }
        if (name == "text-box-trim" || name == "text-box-edge" || name == "line-fit-edge" || name == "text-box") {
            // text-box-trim: none | trim-start | trim-end | trim-both
            // text-box-edge: auto | <text-edge>; line-fit-edge: leading | <text-edge>
            // <text-edge>: one keyword, or an over one then an under one
            // text-box: normal | <'text-box-trim'> || <'text-box-edge'>
            auto const trim_of = [](ComponentValue const* value) -> std::optional<std::uint8_t> {
                return is_ident(value, "none") ? std::optional<std::uint8_t>(0)
                    : is_ident(value, "trim-start") ? std::optional<std::uint8_t>(1)
                    : is_ident(value, "trim-end")   ? std::optional<std::uint8_t>(2)
                    : is_ident(value, "trim-both")  ? std::optional<std::uint8_t>(3)
                                                    : std::nullopt;
            };
            auto const over_of = [](ComponentValue const* value) -> std::optional<TextEdgeOver> {
                return is_ident(value, "text") ? std::optional(TextEdgeOver::Text)
                    : is_ident(value, "cap")             ? std::optional(TextEdgeOver::Cap)
                    : is_ident(value, "ex")              ? std::optional(TextEdgeOver::Ex)
                    : is_ident(value, "ideographic")     ? std::optional(TextEdgeOver::Ideographic)
                    : is_ident(value, "ideographic-ink") ? std::optional(TextEdgeOver::IdeographicInk)
                                                         : std::nullopt;
            };
            auto const under_of = [](ComponentValue const* value) -> std::optional<TextEdgeUnder> {
                return is_ident(value, "text") ? std::optional(TextEdgeUnder::Text)
                    : is_ident(value, "alphabetic")      ? std::optional(TextEdgeUnder::Alphabetic)
                    : is_ident(value, "ideographic")     ? std::optional(TextEdgeUnder::Ideographic)
                    : is_ident(value, "ideographic-ink") ? std::optional(TextEdgeUnder::IdeographicInk)
                                                         : std::nullopt;
            };
            // A <text-edge> of one or two keywords starting at `at`; how
            // many it took, zero for none.
            auto const edge_at = [&](std::size_t at, TextEdge& edge) -> std::size_t {
                if (at >= values.size())
                    return 0;
                std::optional<TextEdgeOver> const over = over_of(values[at]);
                std::optional<TextEdgeUnder> const under = at + 1 < values.size() ? under_of(values[at + 1]) : std::nullopt;
                if (over && under) {
                    edge = TextEdge { false, *over, *under };
                    return 2;
                }
                if (over) {
                    // One keyword: the same line under where there is one
                    // of that name, the text edge under cap and ex.
                    TextEdgeUnder const same = *over == TextEdgeOver::Ideographic ? TextEdgeUnder::Ideographic
                        : *over == TextEdgeOver::IdeographicInk                    ? TextEdgeUnder::IdeographicInk
                                                                                   : TextEdgeUnder::Text;
                    edge = TextEdge { false, *over, same };
                    return 1;
                }
                if (is_ident(values[at], "alphabetic")) {
                    edge = TextEdge { false, TextEdgeOver::Text, TextEdgeUnder::Alphabetic };
                    return 1;
                }
                return 0;
            };
            if (values.empty())
                return;
            if (name == "text-box-trim") {
                if (std::optional<std::uint8_t> const trim = values.size() == 1 ? trim_of(values[0]) : std::nullopt)
                    style.text_box_trim = *trim;
                return;
            }
            if (name == "text-box-edge" || name == "line-fit-edge") {
                TextEdge edge;
                bool const automatic = values.size() == 1 && is_ident(values[0], name == "text-box-edge" ? "auto" : "leading");
                if (!automatic && edge_at(0, edge) != values.size())
                    return;
                (name == "text-box-edge" ? style.text_box_edge : style.line_fit_edge) = edge;
                return;
            }
            if (values.size() == 1 && is_ident(values[0], "normal")) {
                style.text_box_trim = 0;
                style.text_box_edge = TextEdge {};
                return;
            }
            // The two in either order; an edge alone trims both sides.
            std::optional<std::uint8_t> trim;
            std::optional<TextEdge> edge;
            for (std::size_t at = 0; at < values.size();) {
                TextEdge read;
                if (std::optional<std::uint8_t> const one = trim_of(values[at]); one && !trim) {
                    trim = one;
                    ++at;
                } else if (is_ident(values[at], "auto") && !edge) {
                    edge = TextEdge {};
                    ++at;
                } else if (std::size_t const took = edge ? 0 : edge_at(at, read)) {
                    edge = read;
                    at += took;
                } else {
                    return;
                }
            }
            style.text_box_trim = trim.value_or(3);
            style.text_box_edge = edge.value_or(TextEdge {});
            return;
        }
        if (name == "text-wrap" || name == "text-wrap-mode" || name == "text-wrap-style") {
            // [ wrap | nowrap ] || [ auto | balance | pretty | stable ]
            std::optional<bool> wrap;
            std::optional<TextWrapStyle> how;
            for (ComponentValue const* value : values) {
                std::optional<bool> const mode = is_ident(value, "wrap") ? std::optional(true)
                    : is_ident(value, "nowrap")                          ? std::optional(false)
                                                                         : std::nullopt;
                std::optional<TextWrapStyle> const named = is_ident(value, "auto") ? std::optional(TextWrapStyle::Auto)
                    : is_ident(value, "balance")                                   ? std::optional(TextWrapStyle::Balance)
                    : is_ident(value, "pretty")                                    ? std::optional(TextWrapStyle::Pretty)
                    : is_ident(value, "stable")                                    ? std::optional(TextWrapStyle::Stable)
                                                                                   : std::nullopt;
                if (mode && !wrap && name != "text-wrap-style")
                    wrap = mode;
                else if (named && !how && name != "text-wrap-mode")
                    how = named;
                else
                    return;
            }
            if (name != "text-wrap-style")
                style.white_space = with_wrap(style.white_space, wrap.value_or(true));
            if (name != "text-wrap-mode")
                style.text_wrap_style = how.value_or(TextWrapStyle::Auto);
            return;
        }
        if (name == "border-image" || name.starts_with("border-image-")) {
            apply_border_image(style, name, values, context, base);
            return;
        }
        if (name == "white-space") {
            // The shorthand's two parts (css-text-4 section 3: how white space
            // collapses, and whether lines wrap), in either order, a part
            // left out being its initial value; each pair that one of
            // the single keywords below also names is that keyword.
            auto const collapse_of = [&](ComponentValue const* value) -> int {
                return is_ident(value, "collapse") ? 0 : is_ident(value, "preserve") ? 1 : is_ident(value, "preserve-breaks") ? 2
                    : is_ident(value, "break-spaces") ? 3 : -1;
            };
            auto const wrap_of = [&](ComponentValue const* value) -> int {
                return is_ident(value, "wrap") ? 0 : is_ident(value, "nowrap") ? 1 : -1;
            };
            int collapse = -1;
            int wrap = -1;
            bool parts = values.size() == 1 || values.size() == 2;
            for (std::size_t i = 0; parts && i < values.size(); ++i) {
                if (int const found = collapse_of(values[i]); found >= 0 && collapse < 0)
                    collapse = found;
                else if (int const mode = wrap_of(values[i]); mode >= 0 && wrap < 0)
                    wrap = mode;
                else
                    parts = false;
            }
            if (parts && !(values.size() == 1 && (is_ident(values[0], "nowrap") || is_ident(values[0], "break-spaces")))) {
                static constexpr std::optional<WhiteSpace> pairs[4][2] = {
                    { WhiteSpace::Normal, WhiteSpace::NoWrap },
                    { WhiteSpace::PreWrap, WhiteSpace::Pre },
                    { WhiteSpace::PreLine, std::nullopt },
                    { WhiteSpace::BreakSpaces, std::nullopt },
                };
                if (std::optional<WhiteSpace> const named = pairs[collapse < 0 ? 0 : collapse][wrap < 0 ? 0 : wrap])
                    style.white_space = *named;
                return;
            }
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "normal"))
                style.white_space = WhiteSpace::Normal;
            else if (is_ident(values[0], "pre"))
                style.white_space = WhiteSpace::Pre;
            else if (is_ident(values[0], "nowrap"))
                style.white_space = WhiteSpace::NoWrap;
            else if (is_ident(values[0], "pre-wrap"))
                style.white_space = WhiteSpace::PreWrap;
            else if (is_ident(values[0], "pre-line"))
                style.white_space = WhiteSpace::PreLine;
            else if (is_ident(values[0], "break-spaces"))
                style.white_space = WhiteSpace::BreakSpaces;
            return;
        }
        if (name == "word-break") {
            // normal | break-all | keep-all | break-word | auto-phrase |
            // manual: see the enum.
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "normal"))
                style.word_break = WordBreak::Normal;
            else if (is_ident(values[0], "auto-phrase"))
                style.word_break = WordBreak::AutoPhrase;
            else if (is_ident(values[0], "break-all"))
                style.word_break = WordBreak::BreakAll;
            else if (is_ident(values[0], "keep-all"))
                style.word_break = WordBreak::KeepAll;
            else if (is_ident(values[0], "break-word"))
                style.word_break = WordBreak::BreakWord;
            else if (is_ident(values[0], "manual"))
                style.word_break = WordBreak::Manual;
            return;
        }
        if (name == "hyphens") {
            // none | manual | auto. With no dictionary, auto hyphenates
            // where manual does: at the soft hyphens the text holds.
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "none"))
                style.hyphens = Hyphens::None;
            else if (is_ident(values[0], "manual"))
                style.hyphens = Hyphens::Manual;
            else if (is_ident(values[0], "auto"))
                style.hyphens = Hyphens::Auto;
            return;
        }
        if (name == "hyphenate-character") {
            // auto | <string>: what a line broken at a hyphenation
            // opportunity ends with.
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "auto"))
                style.hyphenate_character.reset();
            else if (values[0]->is_token(Token::Type::String))
                style.hyphenate_character = std::string(values[0]->token().value);
            return;
        }
        if (name == "font-feature-settings") {
            parse_font_feature_settings(values, style.font_feature_settings);
            return;
        }
        if (name == "font-variation-settings") {
            parse_font_variation_settings(values, style.font_variation_settings);
            return;
        }
        if (name == "font-variant") {
            parse_font_variant(values, style.font_variant);
            return;
        }
        if (name == "font-language-override") {
            parse_font_language_override(values, style.font_language_override);
            return;
        }
        if (is_font_variant_longhand(name)) {
            parse_font_variant_longhand(name, values, style.font_variant);
            return;
        }
        if (name == "font-kerning") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "auto"))
                style.font_kerning = FontKerning::Auto;
            else if (is_ident(values[0], "normal"))
                style.font_kerning = FontKerning::Normal;
            else if (is_ident(values[0], "none"))
                style.font_kerning = FontKerning::None;
            return;
        }
        if (name == "font-synthesis-weight" || name == "font-synthesis-small-caps"
            || name == "font-synthesis-position") {
            // auto | none
            if (values.size() != 1)
                return;
            bool* const allowed = name == "font-synthesis-weight" ? &style.font_synthesis_weight
                : name == "font-synthesis-small-caps"             ? &style.font_synthesis_small_caps
                                                                  : &style.font_synthesis_position;
            if (is_ident(values[0], "auto"))
                *allowed = true;
            else if (is_ident(values[0], "none"))
                *allowed = false;
            return;
        }
        if (name == "font-synthesis-style") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "auto"))
                style.font_synthesis_style = FontSynthesisStyle::Auto;
            else if (is_ident(values[0], "none"))
                style.font_synthesis_style = FontSynthesisStyle::None;
            else if (is_ident(values[0], "oblique-only"))
                style.font_synthesis_style = FontSynthesisStyle::ObliqueOnly;
            return;
        }
        if (name == "font-synthesis") {
            // none | [ weight || [ style | oblique-only ] || small-caps || position ]:
            // what is named may be faked, what is not may not.
            if (values.size() == 1 && is_ident(values[0], "none")) {
                style.font_synthesis_weight = false;
                style.font_synthesis_style = FontSynthesisStyle::None;
                style.font_synthesis_small_caps = false;
                style.font_synthesis_position = false;
                return;
            }
            if (values.empty())
                return;
            bool weight = false, small_caps = false, position = false;
            std::optional<FontSynthesisStyle> slant;
            for (ComponentValue const* value : values) {
                if (is_ident(value, "weight") && !weight)
                    weight = true;
                else if (is_ident(value, "style") && !slant)
                    slant = FontSynthesisStyle::Auto;
                else if (is_ident(value, "oblique-only") && !slant)
                    slant = FontSynthesisStyle::ObliqueOnly;
                else if (is_ident(value, "small-caps") && !small_caps)
                    small_caps = true;
                else if (is_ident(value, "position") && !position)
                    position = true;
                else
                    return;
            }
            style.font_synthesis_weight = weight;
            style.font_synthesis_style = slant.value_or(FontSynthesisStyle::None);
            style.font_synthesis_small_caps = small_caps;
            style.font_synthesis_position = position;
            return;
        }
        if (name == "overflow-wrap" || name == "word-wrap") {
            // normal | break-word | anywhere; word-wrap is the old name.
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "normal"))
                style.overflow_wrap = OverflowWrap::Normal;
            else if (is_ident(values[0], "break-word"))
                style.overflow_wrap = OverflowWrap::BreakWord;
            else if (is_ident(values[0], "anywhere"))
                style.overflow_wrap = OverflowWrap::Anywhere;
            return;
        }
        if (name == "line-break") {
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "auto"))
                style.line_break = LineBreakMode::Auto;
            else if (is_ident(values[0], "loose"))
                style.line_break = LineBreakMode::Loose;
            else if (is_ident(values[0], "normal"))
                style.line_break = LineBreakMode::Normal;
            else if (is_ident(values[0], "strict"))
                style.line_break = LineBreakMode::Strict;
            else if (is_ident(values[0], "anywhere"))
                style.line_break = LineBreakMode::Anywhere;
            return;
        }
        if (name == "text-transform") {
            // none | capitalize | uppercase | lowercase | math-auto. The
            // full-width and full-size-kana keywords are not written, and a
            // declaration naming one is dropped rather than half-applied.
            if (values.size() != 1)
                return;
            if (is_ident(values[0], "none"))
                style.text_transform = TextTransform::None;
            else if (is_ident(values[0], "capitalize"))
                style.text_transform = TextTransform::Capitalize;
            else if (is_ident(values[0], "uppercase"))
                style.text_transform = TextTransform::Uppercase;
            else if (is_ident(values[0], "lowercase"))
                style.text_transform = TextTransform::Lowercase;
            else if (is_ident(values[0], "math-auto"))
                style.text_transform = TextTransform::MathAuto;
            return;
        }
        if (name == "initial-letter") {
            // normal | <number [1,∞]> <integer [1,∞]> | <number [1,∞]> && [ drop | raise ]?
            if (values.size() == 1 && is_ident(values[0], "normal")) {
                style.initial_letter = InitialLetter {};
                return;
            }
            auto const plain_number_of = [&](ComponentValue const* value) -> std::optional<double> {
                if (value->is_token(Token::Type::Number))
                    return value->token().numeric_value;
                return parse_number_value(*value);
            };
            auto const sink_of = [&](ComponentValue const* value) -> std::optional<InitialLetter::Sink> {
                if (is_ident(value, "drop"))
                    return InitialLetter::Sink::Drop;
                if (is_ident(value, "raise"))
                    return InitialLetter::Sink::Raise;
                return std::nullopt;
            };
            if (values.empty() || values.size() > 2)
                return;
            InitialLetter made;
            std::size_t const size_at = values.size() == 2 && sink_of(values[0]) ? 1 : 0;
            std::optional<double> const size = plain_number_of(values[size_at]);
            if (!size || !(*size >= 1))
                return;
            made.size = static_cast<float>(*size);
            if (values.size() == 2) {
                ComponentValue const* const other = values[1 - size_at];
                if (std::optional<InitialLetter::Sink> const keyword = sink_of(other)) {
                    made.sink = *keyword;
                } else if (size_at == 0) {
                    // An integer: written as one, or a calculation rounded to one.
                    std::optional<double> const lines = plain_number_of(other);
                    bool const whole = !other->is_token(Token::Type::Number)
                        || other->token().numeric_type == Token::NumericType::Integer || other->token().unit == calculated_number;
                    if (!lines || !whole || std::round(*lines) < 1)
                        return;
                    made.sink = InitialLetter::Sink::Lines;
                    made.lines = static_cast<int>(std::min(std::round(*lines), 2147483647.0));
                } else {
                    return;
                }
            }
            style.initial_letter = made;
            return;
        }
        if (name == "vertical-align" || name == "alignment-baseline" || name == "baseline-shift" || name == "baseline-source"
            || name == "dominant-baseline") {
            // css-inline-3 §4: vertical-align is
            // [ first | last ] || <'alignment-baseline'> || <'baseline-shift'>,
            // a part left out taking its initial value.
            auto const metric_of = [&](ComponentValue const* value, std::string_view initial) -> std::optional<BaselineMetric> {
                struct Keyword {
                    std::string_view name;
                    BaselineMetric metric;
                };
                static constexpr Keyword keywords[] = {
                    { "text-bottom", BaselineMetric::TextBottom },
                    { "alphabetic", BaselineMetric::Alphabetic },
                    { "ideographic", BaselineMetric::Ideographic },
                    { "middle", BaselineMetric::Middle },
                    { "central", BaselineMetric::Central },
                    { "mathematical", BaselineMetric::Mathematical },
                    { "hanging", BaselineMetric::Hanging },
                    { "text-top", BaselineMetric::TextTop },
                };
                if (is_ident(value, initial))
                    return BaselineMetric::Baseline;
                for (Keyword const& keyword : keywords) {
                    if (is_ident(value, keyword.name))
                        return keyword.metric;
                }
                return std::nullopt;
            };
            struct Shifted {
                VerticalAlign::Shift shift;
                LengthPercent offset;
            };
            auto const shift_of = [&](ComponentValue const* value) -> std::optional<Shifted> {
                struct Keyword {
                    std::string_view name;
                    VerticalAlign::Shift shift;
                };
                static constexpr Keyword keywords[] = {
                    { "sub", VerticalAlign::Shift::Sub },
                    { "super", VerticalAlign::Shift::Super },
                    { "top", VerticalAlign::Shift::Top },
                    { "center", VerticalAlign::Shift::Center },
                    { "bottom", VerticalAlign::Shift::Bottom },
                };
                for (Keyword const& keyword : keywords) {
                    if (is_ident(value, keyword.name))
                        return Shifted { keyword.shift, LengthPercent::px(0) };
                }
                if (auto const length = parse_length_percent(*value, context, false))
                    return Shifted { VerticalAlign::Shift::Length, *length };
                return std::nullopt;
            };
            auto const source_of = [&](ComponentValue const* value) -> std::optional<VerticalAlign::Source> {
                if (is_ident(value, "first"))
                    return VerticalAlign::Source::First;
                if (is_ident(value, "last"))
                    return VerticalAlign::Source::Last;
                return std::nullopt;
            };
            if (name == "dominant-baseline") {
                if (std::optional<BaselineMetric> const metric = values.size() == 1 ? metric_of(values[0], "auto") : std::nullopt)
                    style.dominant_baseline = *metric;
                return;
            }
            if (name == "alignment-baseline") {
                if (std::optional<BaselineMetric> const metric = values.size() == 1 ? metric_of(values[0], "baseline") : std::nullopt)
                    style.vertical_align.alignment = *metric;
                return;
            }
            if (name == "baseline-shift") {
                if (std::optional<Shifted> const shifted = values.size() == 1 ? shift_of(values[0]) : std::nullopt) {
                    style.vertical_align.shift = shifted->shift;
                    style.vertical_align.offset = shifted->offset;
                }
                return;
            }
            if (name == "baseline-source") {
                if (values.size() != 1)
                    return;
                if (is_ident(values[0], "auto"))
                    style.vertical_align.source = VerticalAlign::Source::Auto;
                else if (std::optional<VerticalAlign::Source> const source = source_of(values[0]))
                    style.vertical_align.source = *source;
                return;
            }
            std::optional<VerticalAlign::Source> source;
            std::optional<BaselineMetric> alignment;
            std::optional<Shifted> shifted;
            for (ComponentValue const* value : values) {
                if (std::optional<VerticalAlign::Source> const one = source_of(value); one && !source)
                    source = one;
                else if (std::optional<BaselineMetric> const metric = metric_of(value, "baseline"); metric && !alignment)
                    alignment = metric;
                else if (std::optional<Shifted> const moved = shift_of(value); moved && !shifted)
                    shifted = moved;
                else
                    return;
            }
            if (values.empty())
                return;
            VerticalAlign made;
            made.source = source.value_or(VerticalAlign::Source::Auto);
            made.alignment = alignment.value_or(BaselineMetric::Baseline);
            if (shifted) {
                made.shift = shifted->shift;
                made.offset = shifted->offset;
            }
            style.vertical_align = made;
            return;
        }
        if (name == "list-style-image") {
            if (values.size() == 1)
                if (std::optional<BackgroundImage> image = parse_background_image(*values[0], context, style.color, base))
                    style.list_style_image = image->none() ? std::nullopt : std::optional<BackgroundImage>(std::move(*image));
            return;
        }
        if (name == "list-style") {
            // The shorthand's picture: the one value that is an image; it
            // resets to none when none is written.
            style.list_style_image.reset();
            for (ComponentValue const* value : values) {
                if (is_ident(value, "none"))
                    continue;
                if (std::optional<BackgroundImage> image = parse_background_image(*value, context, style.color, base);
                    image && !image->none()) {
                    style.list_style_image = std::move(*image);
                    break;
                }
            }
        }
        if (name == "list-style-position" || name == "list-style") {
            // The shorthand carries the type and the image as well, so each
            // longhand takes the first value it recognises and leaves the
            // rest to the others; the shorthand resets what nothing names.
            if (name == "list-style")
                style.list_style_position = ListStylePosition::Outside;
            for (ComponentValue const* value : values) {
                if (is_ident(value, "inside")) {
                    style.list_style_position = ListStylePosition::Inside;
                    break;
                }
                if (is_ident(value, "outside")) {
                    style.list_style_position = ListStylePosition::Outside;
                    break;
                }
            }
            if (name == "list-style-position")
                return;
        }
        if (name == "list-style-type" || name == "list-style") {
            if (name == "list-style-type") {
                if (values.size() == 1) {
                    if (auto const type = read_counter_style(values[0], true))
                        style.list_style_type = *type;
                }
                return;
            }
            // The shorthand carries position and image too (css-lists-3
            // §3.5): the type is the value that is neither, and a `none`
            // is the type's unless something else is — then it is the
            // image's. A shorthand that names no type resets it.
            std::optional<ListStyleType> type;
            bool none = false;
            for (ComponentValue const* value : values) {
                if (is_ident(value, "inside") || is_ident(value, "outside"))
                    continue;
                if (is_ident(value, "none")) {
                    none = true;
                    continue;
                }
                if (value->is_token(Token::Type::Url) || (value->is_function() && !ascii_ci_equals(value->function().name, "symbols")))
                    continue; // the image
                if (!type)
                    type = read_counter_style(value, true);
            }
            if (type)
                style.list_style_type = *type;
            else if (none)
                style.list_style_type = ListStyleType::none();
            else
                style.list_style_type = ListStyleType();
            return;
        }
        // css-text-decor-4 §2–§4: the decoration's lines, style, color and
        // thickness, the shorthand that sets the four, and how underlines sit
        // (offset, position) and skip the ink. A declaration that does not
        // parse whole changes nothing.
        auto const decoration_lines = [&](std::vector<ComponentValue const*> const& list) -> std::optional<std::uint8_t> {
            if (list.size() == 1 && is_ident(list[0], "none"))
                return 0;
            std::uint8_t lines = 0;
            for (ComponentValue const* value : list) {
                std::uint8_t bit = 0;
                if (is_ident(value, "underline"))
                    bit = DecorationLine::Underline;
                else if (is_ident(value, "overline"))
                    bit = DecorationLine::Overline;
                else if (is_ident(value, "line-through"))
                    bit = DecorationLine::LineThrough;
                else if (is_ident(value, "blink"))
                    bit = DecorationLine::Blink;
                else if (list.size() == 1 && is_ident(value, "spelling-error"))
                    bit = DecorationLine::SpellingError;
                else if (list.size() == 1 && is_ident(value, "grammar-error"))
                    bit = DecorationLine::GrammarError;
                if (bit == 0 || (lines & bit))
                    return std::nullopt;
                lines |= bit;
            }
            return lines == 0 ? std::nullopt : std::optional<std::uint8_t>(lines);
        };
        auto const decoration_style = [&](ComponentValue const* value) -> std::optional<DecorationStyle> {
            if (is_ident(value, "solid"))
                return DecorationStyle::Solid;
            if (is_ident(value, "double"))
                return DecorationStyle::Double;
            if (is_ident(value, "dotted"))
                return DecorationStyle::Dotted;
            if (is_ident(value, "dashed"))
                return DecorationStyle::Dashed;
            if (is_ident(value, "wavy"))
                return DecorationStyle::Wavy;
            return std::nullopt;
        };
        // A length, or a percentage of 1em, in px; `auto` (and for the
        // thickness `from-font`) as keywords.
        auto const decoration_length = [&](ComponentValue const* value, bool from_font) -> std::optional<DecorationLength> {
            if (is_ident(value, "auto"))
                return DecorationLength {};
            if (from_font && is_ident(value, "from-font"))
                return DecorationLength { DecorationLength::Kind::FromFont };
            std::optional<LengthPercent> const length = parse_length_percent(*value, context, false);
            if (!length)
                return std::nullopt;
            switch (length->kind) {
            case LengthPercent::Kind::Px:
                return DecorationLength { DecorationLength::Kind::Length, length->value, 0 };
            case LengthPercent::Kind::Percent:
                return DecorationLength { DecorationLength::Kind::Percent, length->value, 0 };
            case LengthPercent::Kind::Calc:
                return DecorationLength { DecorationLength::Kind::Percent, length->percent, length->value };
            default:
                return std::nullopt;
            }
        };
        auto const decoration_color = [&](ComponentValue const* value) -> std::optional<std::pair<Color, bool>> {
            if (is_ident(value, "currentcolor"))
                return std::pair { style.color, true };
            if (std::optional<Color> const parsed = parse_color_component(*value, style.color))
                return std::pair { *parsed, false };
            return std::nullopt;
        };
        if (name == "text-decoration-line") {
            if (std::optional<std::uint8_t> const lines = decoration_lines(values))
                style.text_decoration_line = *lines;
            return;
        }
        if (name == "text-decoration-style") {
            if (values.size() == 1)
                if (std::optional<DecorationStyle> const parsed = decoration_style(values[0]))
                    style.text_decoration_style = *parsed;
            return;
        }
        if (name == "text-decoration-color") {
            if (values.size() == 1)
                if (auto const color = decoration_color(values[0])) {
                    style.text_decoration_color = color->first;
                    style.text_decoration_current_color = color->second;
                }
            return;
        }
        if (name == "text-decoration-thickness" || name == "text-underline-offset") {
            bool const thickness = name == "text-decoration-thickness";
            if (values.size() == 1)
                if (std::optional<DecorationLength> const length = decoration_length(values[0], thickness))
                    (thickness ? style.text_decoration_thickness : style.text_underline_offset) = *length;
            return;
        }
        if (name == "text-decoration") {
            // <line> || <style> || <color> || <thickness>, each at most once;
            // what is left out goes back to its initial value.
            std::vector<ComponentValue const*> line_words;
            std::optional<DecorationStyle> parsed_style;
            std::optional<std::pair<Color, bool>> parsed_color;
            std::optional<DecorationLength> parsed_thickness;
            bool lines_closed = false; // the line keywords are one run
            for (ComponentValue const* value : values) {
                bool const line_word = is_ident(value, "none") || is_ident(value, "underline") || is_ident(value, "overline")
                    || is_ident(value, "line-through") || is_ident(value, "blink") || is_ident(value, "spelling-error")
                    || is_ident(value, "grammar-error");
                if (line_word) {
                    if (lines_closed)
                        return;
                    line_words.push_back(value);
                    continue;
                }
                if (!line_words.empty())
                    lines_closed = true;
                if (!parsed_style)
                    if (std::optional<DecorationStyle> const parsed = decoration_style(value)) {
                        parsed_style = parsed;
                        continue;
                    }
                if (!parsed_thickness && !value->is_token(Token::Type::Ident))
                    if (std::optional<DecorationLength> const parsed = decoration_length(value, false)) {
                        parsed_thickness = parsed;
                        continue;
                    }
                if (!parsed_thickness && (is_ident(value, "auto") || is_ident(value, "from-font"))) {
                    parsed_thickness = decoration_length(value, true);
                    continue;
                }
                if (!parsed_color)
                    if (auto const color = decoration_color(value)) {
                        parsed_color = color;
                        continue;
                    }
                return;
            }
            std::uint8_t lines = 0;
            if (!line_words.empty()) {
                std::optional<std::uint8_t> const parsed = decoration_lines(line_words);
                if (!parsed)
                    return;
                lines = *parsed;
            }
            if (values.empty())
                return;
            style.text_decoration_line = lines;
            style.text_decoration_style = parsed_style.value_or(DecorationStyle::Solid);
            style.text_decoration_color = parsed_color ? parsed_color->first : style.color;
            style.text_decoration_current_color = parsed_color ? parsed_color->second : true;
            style.text_decoration_thickness = parsed_thickness.value_or(DecorationLength {});
            return;
        }
        if (name == "text-underline-position") {
            // auto | [ from-font | under ] || [ left | right ]
            if (values.size() == 1 && is_ident(values[0], "auto")) {
                style.text_underline_position = 0;
                return;
            }
            std::uint8_t position = 0;
            for (ComponentValue const* value : values) {
                std::uint8_t bit = 0;
                if (is_ident(value, "from-font"))
                    bit = UnderlinePosition::FromFont;
                else if (is_ident(value, "under"))
                    bit = UnderlinePosition::Under;
                else if (is_ident(value, "left"))
                    bit = UnderlinePosition::Left;
                else if (is_ident(value, "right"))
                    bit = UnderlinePosition::Right;
                std::uint8_t const group = (bit & (UnderlinePosition::FromFont | UnderlinePosition::Under))
                    ? (UnderlinePosition::FromFont | UnderlinePosition::Under)
                    : (UnderlinePosition::Left | UnderlinePosition::Right);
                if (bit == 0 || (position & group))
                    return;
                position |= bit;
            }
            if (values.empty() || values.size() > 2)
                return;
            style.text_underline_position = position;
            return;
        }
        if (name == "text-decoration-skip-ink") {
            if (values.size() == 1) {
                if (is_ident(values[0], "auto"))
                    style.text_decoration_skip_ink = SkipInk::Auto;
                else if (is_ident(values[0], "none"))
                    style.text_decoration_skip_ink = SkipInk::None;
                else if (is_ident(values[0], "all"))
                    style.text_decoration_skip_ink = SkipInk::All;
            }
            return;
        }

        // Borders.
        auto const apply_border_shorthand = [&](BorderSide& side, bool& color_set) {
            BorderSide result;
            result.width = 3; // medium, when a style appears without a width
            bool style_seen = false;
            bool color_seen = false;
            for (ComponentValue const* value : values) {
                if (auto border_style = parse_border_style(*value)) {
                    result.style = *border_style;
                    style_seen = true;
                    continue;
                }
                if (auto width = parse_border_width(*value, context)) {
                    result.width = *width;
                    continue;
                }
                if (auto color = parse_color_component(*value, style.color)) {
                    result.color = *color;
                    // currentcolor written out is what an omitted color
                    // is: the element's color, settled when it is known.
                    color_seen = !is_ident(value, "currentcolor");
                    continue;
                }
                return false; // junk: whole declaration ignored
            }
            if (!style_seen)
                result.style = BorderStyle::None;
            side = result;
            color_set = color_seen;
            return true;
        };

        if (name == "border") {
            if (!apply_border_shorthand(style.border_top, border_top_color_set))
                return;
            style.border_right = style.border_top;
            style.border_bottom = style.border_top;
            style.border_left = style.border_top;
            border_right_color_set = border_top_color_set;
            border_bottom_color_set = border_top_color_set;
            border_left_color_set = border_top_color_set;
            style.border_image.reset();
            return;
        }
        if (name == "border-top") {
            apply_border_shorthand(style.border_top, border_top_color_set);
            return;
        }
        if (name == "border-right") {
            apply_border_shorthand(style.border_right, border_right_color_set);
            return;
        }
        if (name == "border-bottom") {
            apply_border_shorthand(style.border_bottom, border_bottom_color_set);
            return;
        }
        if (name == "border-left") {
            apply_border_shorthand(style.border_left, border_left_color_set);
            return;
        }
        if (name == "border-width") {
            std::vector<float> widths;
            for (ComponentValue const* value : values) {
                auto width = parse_border_width(*value, context);
                if (!width)
                    return;
                widths.push_back(*width);
            }
            if (widths.empty() || widths.size() > 4)
                return;
            style.border_top.width = widths[0];
            style.border_right.width = widths.size() > 1 ? widths[1] : widths[0];
            style.border_bottom.width = widths.size() > 2 ? widths[2] : widths[0];
            style.border_left.width = widths.size() > 3 ? widths[3] : style.border_right.width;
            return;
        }
        if (name == "border-style") {
            std::vector<BorderStyle> styles;
            for (ComponentValue const* value : values) {
                auto border_style = parse_border_style(*value);
                if (!border_style)
                    return;
                styles.push_back(*border_style);
            }
            if (styles.empty() || styles.size() > 4)
                return;
            style.border_top.style = styles[0];
            style.border_right.style = styles.size() > 1 ? styles[1] : styles[0];
            style.border_bottom.style = styles.size() > 2 ? styles[2] : styles[0];
            style.border_left.style = styles.size() > 3 ? styles[3] : style.border_right.style;
            return;
        }
        // css-ui-4 §3: the outline. Its style takes `auto` (the platform's
        // focus ring) and no `hidden`; its color takes `invert`, which no
        // engine draws any more and reads as currentColor.
        auto const outline_style = [&](ComponentValue const& value) -> std::optional<std::pair<BorderStyle, bool>> {
            if (is_ident(&value, "auto"))
                return std::pair { BorderStyle::Solid, true };
            if (is_ident(&value, "hidden"))
                return std::nullopt;
            if (std::optional<BorderStyle> const parsed = parse_border_style(value))
                return std::pair { *parsed, false };
            return std::nullopt;
        };
        auto const outline_color = [&](ComponentValue const& value) -> std::optional<std::pair<Color, bool>> {
            if (is_ident(&value, "invert") || is_ident(&value, "currentcolor"))
                return std::pair { style.color, true };
            if (std::optional<Color> const parsed = parse_color_component(value, style.color))
                return std::pair { *parsed, false };
            return std::nullopt;
        };
        if (name == "outline") {
            ComputedStyle::Outline result;
            for (ComponentValue const* value : values) {
                if (auto const parsed = outline_style(*value)) {
                    result.style = parsed->first;
                    result.automatic = parsed->second;
                    continue;
                }
                if (auto const width = parse_border_width(*value, context)) {
                    result.width = *width;
                    continue;
                }
                if (auto const color = outline_color(*value)) {
                    result.color = color->first;
                    result.current_color = color->second;
                    continue;
                }
                return; // junk: the whole declaration is dropped
            }
            result.offset = style.outline.offset; // not part of the shorthand
            style.outline = result;
            return;
        }
        if (name == "outline-style") {
            if (values.size() != 1)
                return;
            if (auto const parsed = outline_style(*values[0])) {
                style.outline.style = parsed->first;
                style.outline.automatic = parsed->second;
            }
            return;
        }
        if (name == "outline-width") {
            if (values.size() == 1) {
                if (auto const width = parse_border_width(*values[0], context))
                    style.outline.width = *width;
            }
            return;
        }
        if (name == "outline-color") {
            if (values.size() == 1) {
                if (auto const color = outline_color(*values[0])) {
                    style.outline.color = color->first;
                    style.outline.current_color = color->second;
                }
            }
            return;
        }
        if (name == "box-shadow" || name == "text-shadow") {
            bool const box = name == "box-shadow";
            if (std::optional<Shadows> parsed = parse_shadows(values, context, style.color, box)) {
                std::shared_ptr<Shadows const> list = parsed->empty() ? nullptr : std::make_shared<Shadows const>(std::move(*parsed));
                (box ? style.box_shadow : style.text_shadow) = std::move(list);
            }
            return;
        }
        if (name == "outline-offset") {
            if (values.size() == 1) {
                std::optional<LengthPercent> const length = parse_length_percent(*values[0], context, false, false);
                if (length && length->kind == LengthPercent::Kind::Px)
                    style.outline.offset = length->value;
            }
            return;
        }
        if (name == "border-color") {
            std::vector<Color> colors;
            for (ComponentValue const* value : values) {
                auto color = parse_color_component(*value, style.color);
                if (!color)
                    return;
                colors.push_back(*color);
            }
            if (colors.empty() || colors.size() > 4)
                return;
            style.border_top.color = colors[0];
            style.border_right.color = colors.size() > 1 ? colors[1] : colors[0];
            style.border_bottom.color = colors.size() > 2 ? colors[2] : colors[0];
            style.border_left.color = colors.size() > 3 ? colors[3] : style.border_right.color;
            // A side given currentcolor follows the element's color, as an
            // unset one does: the value is settled once that is known.
            auto const written = [&](std::size_t i) { return !is_ident(values[i], "currentcolor"); };
            std::size_t const n = colors.size();
            border_top_color_set = written(0);
            border_right_color_set = written(n > 1 ? 1 : 0);
            border_bottom_color_set = written(n > 2 ? 2 : 0);
            border_left_color_set = written(n > 3 ? 3 : n > 1 ? 1 : 0);
            return;
        }
        // Rounded corners. A radius is never negative and never auto; the
        // shorthand takes one to four horizontal radii, then a slash and
        // one to four vertical ones, in the order top-left, top-right,
        // bottom-right, bottom-left.
        if (name == "border-radius" || (name.starts_with("border-") && name.ends_with("-radius"))) {
            auto const radii = [&](std::vector<ComponentValue const*> const& list,
                                   std::vector<LengthPercent>& out) {
                for (ComponentValue const* value : list) {
                    std::optional<LengthPercent> const length
                        = parse_length_percent(*value, context, false, true);
                    if (!length)
                        return false;
                    // A written radius is never negative; what a calc()
                    // works out to is settled where it is used and clamped
                    // to zero there, so it is not thrown out here.
                    if (!value->is_function() && (length->value < 0 || length->percent < 0))
                        return false;
                    out.push_back(*length);
                }
                return !out.empty() && out.size() <= 4;
            };
            auto const corner = [](std::vector<LengthPercent> const& list, std::size_t at) {
                // One value covers every corner, two the diagonals, three
                // leave the fourth to match the second.
                switch (list.size()) {
                case 1: return list[0];
                case 2: return list[at % 2];
                case 3: return at == 3 ? list[1] : list[at];
                default: return list[at];
                }
            };
            std::vector<ComponentValue const*> horizontal;
            std::vector<ComponentValue const*> vertical;
            bool past_slash = false;
            for (ComponentValue const* value : values) {
                if (value->is_token(Token::Type::Delim) && value->token().delim == U'/') {
                    if (past_slash)
                        return;
                    past_slash = true;
                    continue;
                }
                (past_slash ? vertical : horizontal).push_back(value);
            }
            std::vector<LengthPercent> across;
            std::vector<LengthPercent> down;
            if (!radii(horizontal, across))
                return;
            if (!past_slash)
                down = across; // no slash: the corners are quarter circles
            else if (!radii(vertical, down))
                return;
            if (name == "border-radius") {
                CornerRadius* const corners[4] = { &style.border_top_left_radius,
                    &style.border_top_right_radius, &style.border_bottom_right_radius,
                    &style.border_bottom_left_radius };
                for (std::size_t at = 0; at < 4; ++at) {
                    corners[at]->x = corner(across, at);
                    corners[at]->y = corner(down, at);
                }
                return;
            }
            // A corner longhand: one length, or two for an ellipse.
            if (past_slash || across.size() > 2)
                return;
            CornerRadius* corner_style = nullptr;
            if (name == "border-top-left-radius")
                corner_style = &style.border_top_left_radius;
            else if (name == "border-top-right-radius")
                corner_style = &style.border_top_right_radius;
            else if (name == "border-bottom-right-radius")
                corner_style = &style.border_bottom_right_radius;
            else if (name == "border-bottom-left-radius")
                corner_style = &style.border_bottom_left_radius;
            if (!corner_style)
                return;
            corner_style->x = across[0];
            corner_style->y = across.size() > 1 ? across[1] : across[0];
            return;
        }
        if (name.starts_with("border-") && values.size() == 1) {
            // The side longhands: border-top-width, border-left-style,
            // border-bottom-color and the rest.
            std::string_view const rest = std::string_view(name).substr(7);
            BorderSide* side = nullptr;
            bool* color_flag = nullptr;
            std::string_view property;
            auto const pick = [&](std::string_view prefix, BorderSide& candidate, bool& flag) {
                if (!rest.starts_with(prefix))
                    return false;
                side = &candidate;
                color_flag = &flag;
                property = rest.substr(prefix.size());
                return true;
            };
            if (pick("top-", style.border_top, border_top_color_set)
                || pick("right-", style.border_right, border_right_color_set)
                || pick("bottom-", style.border_bottom, border_bottom_color_set)
                || pick("left-", style.border_left, border_left_color_set)) {
                if (property == "width") {
                    if (auto width = parse_border_width(*values[0], context))
                        side->width = *width;
                } else if (property == "style") {
                    if (auto border_style = parse_border_style(*values[0])) {
                        side->style = *border_style;
                    }
                } else if (property == "color") {
                    if (auto color = parse_color_component(*values[0], style.color)) {
                        side->color = *color;
                        *color_flag = !is_ident(values[0], "currentcolor");
                    }
                }
                return;
            }
        }
        if (name.starts_with("animation") || name.starts_with("transition")) {
            if (apply_animation_property(style, name, values))
                return;
        }
        if (name.starts_with("anchor-") || name.starts_with("position-")) {
            if (apply_anchor_property(style, name, values, declaration_tree()))
                return;
        }
        if (name.ends_with("timeline") || name.find("timeline-") != std::string::npos) {
            if (apply_timeline_property(style, name, values))
                return;
        }
        if (name.starts_with("text-") || name.starts_with("ruby-")) {
            if (apply_text_decor_property(style, name, values,
                    [&](ComponentValue const& value) { return parse_length_percent(value, context, false); },
                    [](ComponentValue const& value, ComputedStyle& to) {
                        if (is_ident(&value, "currentcolor")) {
                            to.text_emphasis_color.reset();
                            return true;
                        }
                        std::optional<Color> const parsed = parse_color_component(value, to.color);
                        if (parsed)
                            to.text_emphasis_color = parsed;
                        return parsed.has_value();
                    }))
                return;
        }
        if (apply_overflow_property(style, name, values,
                [&](ComponentValue const& value, bool allow_percent) { return parse_length_percent(value, context, false, allow_percent); }))
            return;
        if (name.starts_with("scroll-") || name.starts_with("overscroll-")) {
            if (apply_scroll_property(style, name, values,
                    [&](ComponentValue const& value, bool allow_auto) { return parse_length_percent(value, context, allow_auto); }))
                return;
        }
        // Unknown properties fall on the floor, by design.
        note_gap("css property", name);
    }

    // css-values-4 §6.2: a <time> in ms — a dimension in s or ms, or a
    // calculation of them (worked by the length evaluator with each second
    // a thousand px, which is the arithmetic of times as well).
    static std::optional<double> parse_time(ComponentValue const& value)
    {
        if (value.is_token(Token::Type::Dimension)) {
            Token const& token = value.token();
            if (ascii_ci_equals(token.unit, "s"))
                return token.numeric_value * 1000;
            if (ascii_ci_equals(token.unit, "ms"))
                return token.numeric_value;
            return std::nullopt;
        }
        if (!value.is_function())
            return std::nullopt;
        std::string const function = lowercase_name(value.function().name);
        if (!is_math_function(function))
            return std::nullopt;
        // The same tree with every time a length: refused if it holds a
        // length of its own.
        bool foreign = false;
        auto const convert = [&foreign](auto const& self, ComponentValue const& item) -> ComponentValue {
            if (item.is_token(Token::Type::Dimension)) {
                Token token = item.token();
                if (ascii_ci_equals(token.unit, "s") || ascii_ci_equals(token.unit, "ms")) {
                    token.numeric_value *= ascii_ci_equals(token.unit, "s") ? 1000 : 1;
                    token.unit = "px";
                } else {
                    foreign = true;
                }
                return ComponentValue { token };
            }
            if (item.is_token(Token::Type::Percentage))
                foreign = true;
            if (item.is_function()) {
                FunctionValue function_value { item.function().name, {} };
                for (ComponentValue const& inner : item.function().values)
                    function_value.values.push_back(self(self, inner));
                return ComponentValue { std::move(function_value) };
            }
            if (item.is_block()) {
                SimpleBlock block { item.block().open, {} };
                for (ComponentValue const& inner : item.block().values)
                    block.values.push_back(self(self, inner));
                return ComponentValue { std::move(block) };
            }
            return item;
        };
        ComponentValue const converted = convert(convert, value);
        if (foreign)
            return std::nullopt;
        std::optional<LengthPercent> const length = parse_length_percent(converted, LengthContext {}, false, false);
        if (!length || length->kind != LengthPercent::Kind::Px)
            return std::nullopt;
        return static_cast<double>(length->value);
    }

    // A <custom-ident>: an identifier that is none of the CSS-wide keywords
    // (and not `default`, which is reserved).
    static bool is_custom_ident(std::string_view text)
    {
        for (std::string_view const keyword : { "initial", "inherit", "unset", "revert", "revert-layer", "default" }) {
            if (ascii_ci_equals(text, keyword))
                return false;
        }
        return true;
    }

    // One item of animation-timeline (scroll-animations-1 §4.1).
    std::optional<TimelineRef> parse_timeline_ref(Values const& item) const
    {
        TimelineRef ref;
        if (item.size() != 1)
            return std::nullopt;
        ComponentValue const& value = *item[0];
        if (is_ident(&value, "auto"))
            return ref;
        if (is_ident(&value, "none")) {
            ref.kind = TimelineRef::Kind::None;
            return ref;
        }
        if (value.is_token(Token::Type::Ident) && value.token().value.starts_with("--")) {
            ref.kind = TimelineRef::Kind::Named;
            ref.name = value.token().value;
            return ref;
        }
        if (!value.is_function())
            return std::nullopt;
        std::string const function = lowercase_name(value.function().name);
        Values const arguments = significant(value.function().values);
        bool axis_seen = false;
        auto const axis_of = [&](ComponentValue const* word) -> bool {
            static constexpr std::pair<std::string_view, TimelineRef::Axis> axes[] = { { "block", TimelineRef::Axis::Block },
                { "inline", TimelineRef::Axis::Inline }, { "x", TimelineRef::Axis::X }, { "y", TimelineRef::Axis::Y } };
            for (auto const& [text, axis] : axes) {
                if (!axis_seen && is_ident(word, text)) {
                    ref.axis = axis;
                    axis_seen = true;
                    return true;
                }
            }
            return false;
        };
        if (function == "scroll") {
            ref.kind = TimelineRef::Kind::Scroll;
            bool scroller_seen = false;
            for (ComponentValue const* word : arguments) {
                if (axis_of(word))
                    continue;
                if (!scroller_seen && (is_ident(word, "nearest") || is_ident(word, "root") || is_ident(word, "self"))) {
                    ref.scroller = is_ident(word, "root") ? TimelineRef::Scroller::Root
                        : is_ident(word, "self")          ? TimelineRef::Scroller::Self
                                                          : TimelineRef::Scroller::Nearest;
                    scroller_seen = true;
                    continue;
                }
                return std::nullopt;
            }
            return ref;
        }
        if (function == "view") {
            ref.kind = TimelineRef::Kind::View;
            std::vector<std::optional<LengthPercent>> insets;
            bool insets_done = false;
            for (std::size_t i = 0; i < arguments.size(); ++i) {
                if (axis_of(arguments[i])) {
                    insets_done = !insets.empty();
                    continue;
                }
                if (insets_done || insets.size() == 2)
                    return std::nullopt;
                if (is_ident(arguments[i], "auto")) {
                    insets.push_back(std::nullopt);
                    continue;
                }
                std::optional<LengthPercent> const length = parse_length_percent(*arguments[i], LengthContext {}, false);
                if (!length)
                    return std::nullopt;
                insets.push_back(length);
            }
            if (!insets.empty()) {
                ref.inset_start = insets[0];
                ref.inset_end = insets.size() > 1 ? insets[1] : insets[0];
                if (!insets[0])
                    ref.inset_start.reset();
            }
            return ref;
        }
        return std::nullopt;
    }

    // animation-range-start or -end (scroll-animations-1 §4.3): normal, a
    // length or percentage, or a range name with one after it.
    std::optional<TimelineRange> parse_range_edge(Values const& item, float usual) const
    {
        static constexpr std::pair<std::string_view, TimelineRange::Name> names[] = { { "cover", TimelineRange::Name::Cover },
            { "contain", TimelineRange::Name::Contain }, { "entry", TimelineRange::Name::Entry }, { "exit", TimelineRange::Name::Exit },
            { "entry-crossing", TimelineRange::Name::EntryCrossing }, { "exit-crossing", TimelineRange::Name::ExitCrossing },
            { "scroll", TimelineRange::Name::Scroll } };
        TimelineRange edge { TimelineRange::Name::Normal, LengthPercent::percent_of(usual) };
        if (item.size() == 1 && is_ident(item[0], "normal"))
            return edge;
        std::size_t at = 0;
        if (at < item.size() && item[at]->is_token(Token::Type::Ident)) {
            bool found = false;
            for (auto const& [text, name] : names) {
                if (is_ident(item[at], text)) {
                    edge.name = name;
                    found = true;
                }
            }
            if (!found)
                return std::nullopt;
            ++at;
        }
        if (at < item.size()) {
            std::optional<LengthPercent> const offset = parse_length_percent(*item[at], LengthContext {}, false);
            if (!offset)
                return std::nullopt;
            edge.offset = *offset;
            ++at;
        }
        if (at != item.size() || item.empty())
            return std::nullopt;
        return edge;
    }

    // scroll-timeline-*, view-timeline-*, timeline-scope (scroll-animations-1
    // §2.2, §3.2, §4.4). Whether `name` was one of them.
    bool apply_timeline_property(ComputedStyle& style, std::string const& name, Values const& values)
    {
        bool const scroll = name.starts_with("scroll-timeline");
        bool const view = name.starts_with("view-timeline");
        if (!scroll && !view && name != "timeline-scope")
            return false;
        TimelineStyle next = style.timelines ? *style.timelines : TimelineStyle {};
        std::vector<Values> const items = split_commas(values);
        auto const names_of = [&](std::vector<std::string>& into) {
            std::vector<std::string> names;
            for (Values const& item : items) {
                if (item.size() != 1 || !(is_ident(item[0], "none") || (item[0]->is_token(Token::Type::Ident) && item[0]->token().value.starts_with("--"))))
                    return false;
                names.push_back(is_ident(item[0], "none") ? std::string() : item[0]->token().value);
            }
            into = std::move(names);
            return true;
        };
        auto const axis_of = [](ComponentValue const* word) -> std::optional<TimelineRef::Axis> {
            if (is_ident(word, "block"))
                return TimelineRef::Axis::Block;
            if (is_ident(word, "inline"))
                return TimelineRef::Axis::Inline;
            if (is_ident(word, "x"))
                return TimelineRef::Axis::X;
            if (is_ident(word, "y"))
                return TimelineRef::Axis::Y;
            return std::nullopt;
        };
        auto const axes_of = [&](std::vector<TimelineRef::Axis>& into) {
            std::vector<TimelineRef::Axis> axes;
            for (Values const& item : items) {
                std::optional<TimelineRef::Axis> const axis = item.size() == 1 ? axis_of(item[0]) : std::nullopt;
                if (!axis)
                    return false;
                axes.push_back(*axis);
            }
            into = std::move(axes);
            return true;
        };
        bool ok = false;
        if (name == "scroll-timeline-name")
            ok = names_of(next.scroll_names);
        else if (name == "view-timeline-name")
            ok = names_of(next.view_names);
        else if (name == "scroll-timeline-axis")
            ok = axes_of(next.scroll_axes);
        else if (name == "view-timeline-axis")
            ok = axes_of(next.view_axes);
        else if (name == "view-timeline-inset") {
            std::vector<std::pair<std::optional<LengthPercent>, std::optional<LengthPercent>>> insets;
            ok = true;
            for (Values const& item : items) {
                if (item.empty() || item.size() > 2) {
                    ok = false;
                    break;
                }
                std::optional<LengthPercent> both[2];
                for (std::size_t i = 0; i < item.size(); ++i) {
                    if (is_ident(item[i], "auto"))
                        continue;
                    std::optional<LengthPercent> const length = parse_length_percent(*item[i], LengthContext {}, false);
                    if (!length)
                        ok = false;
                    both[i] = length;
                }
                insets.emplace_back(both[0], item.size() > 1 ? both[1] : both[0]);
            }
            if (ok)
                next.view_insets = std::move(insets);
        } else if (name == "scroll-timeline" || name == "view-timeline") {
            // [ <name> <axis>? ]#
            std::vector<std::string> names;
            std::vector<TimelineRef::Axis> axes;
            std::vector<std::pair<std::optional<LengthPercent>, std::optional<LengthPercent>>> insets;
            ok = true;
            for (Values const& item : items) {
                if (item.empty() || item.size() > (view ? 4u : 2u) || !(is_ident(item[0], "none") || (item[0]->is_token(Token::Type::Ident) && item[0]->token().value.starts_with("--")))) {
                    ok = false;
                    break;
                }
                names.push_back(is_ident(item[0], "none") ? std::string() : item[0]->token().value);
                // An axis and, for a view timeline, one or two insets, in either order.
                std::optional<TimelineRef::Axis> axis;
                std::vector<std::optional<LengthPercent>> inset;
                bool inset_done = false;
                for (std::size_t i = 1; i < item.size() && ok; ++i) {
                    if (std::optional<TimelineRef::Axis> const word = axis_of(item[i])) {
                        if (axis)
                            ok = false;
                        axis = word;
                        inset_done = !inset.empty();
                        continue;
                    }
                    if (!view || inset_done || inset.size() == 2) {
                        ok = false;
                    } else if (is_ident(item[i], "auto")) {
                        inset.emplace_back();
                    } else if (std::optional<LengthPercent> const length = parse_length_percent(*item[i], LengthContext {}, false)) {
                        inset.emplace_back(*length);
                    } else {
                        ok = false;
                    }
                }
                if (!ok)
                    break;
                axes.push_back(axis.value_or(TimelineRef::Axis::Block));
                insets.emplace_back(inset.empty() ? std::nullopt : inset[0], inset.empty() ? std::nullopt : inset.back());
            }
            if (ok) {
                (scroll ? next.scroll_names : next.view_names) = std::move(names);
                (scroll ? next.scroll_axes : next.view_axes) = std::move(axes);
                if (view)
                    next.view_insets = std::move(insets);
            }
        } else if (name == "timeline-scope") {
            if (values.size() == 1 && (is_ident(values[0], "none") || is_ident(values[0], "all"))) {
                next.scope.clear();
                next.scope_all = is_ident(values[0], "all");
                ok = true;
            } else {
                ok = names_of(next.scope);
                next.scope_all = false;
            }
        }
        if (!ok)
            return true;
        style.timelines = next == TimelineStyle {} ? nullptr : std::make_shared<TimelineStyle const>(std::move(next));
        return true;
    }

    // The animation-* and transition-* longhands and their shorthands
    // (css-animations-1 §3, -2 §3; css-transitions-1 §2, -2 §3): each a
    // comma-separated list. Whether `name` was one of them.
    bool apply_animation_property(ComputedStyle& style, std::string const& name, Values const& values)
    {
        std::vector<Values> const items = split_commas(values);
        for (Values const& item : items) {
            if (item.empty())
                return true; // an empty item: the declaration is invalid
        }
        auto const one_ident = [](Values const& item) -> std::optional<std::string_view> {
            if (item.size() != 1 || !item[0]->is_token(Token::Type::Ident))
                return std::nullopt;
            return std::string_view(item[0]->token().value);
        };
        auto const easing_of = [](Values const& item) -> std::optional<Easing> {
            if (item.size() != 1)
                return std::nullopt;
            return parse_easing({ *item[0] });
        };
        auto const non_negative_time = [](ComponentValue const& value) -> std::optional<double> {
            std::optional<double> const time = parse_time(value);
            if (!time)
                return std::nullopt;
            if (*time < 0)
                return value.is_function() ? std::optional<double>(0) : std::nullopt;
            return time;
        };
        auto const iteration_count = [](ComponentValue const& value) -> std::optional<double> {
            if (value.is_token(Token::Type::Ident) && ascii_ci_equals(value.token().value, "infinite"))
                return std::numeric_limits<double>::infinity();
            std::optional<double> const number = parse_number_value(value);
            if (!number)
                return std::nullopt;
            if (*number < 0)
                return value.is_function() ? std::optional<double>(0) : std::nullopt;
            return number;
        };
        auto const direction = [](std::string_view word) -> std::optional<PlaybackDirection> {
            if (ascii_ci_equals(word, "normal"))
                return PlaybackDirection::Normal;
            if (ascii_ci_equals(word, "reverse"))
                return PlaybackDirection::Reverse;
            if (ascii_ci_equals(word, "alternate"))
                return PlaybackDirection::Alternate;
            if (ascii_ci_equals(word, "alternate-reverse"))
                return PlaybackDirection::AlternateReverse;
            return std::nullopt;
        };
        auto const fill_mode = [](std::string_view word) -> std::optional<FillMode> {
            if (ascii_ci_equals(word, "none"))
                return FillMode::None;
            if (ascii_ci_equals(word, "forwards"))
                return FillMode::Forwards;
            if (ascii_ci_equals(word, "backwards"))
                return FillMode::Backwards;
            if (ascii_ci_equals(word, "both"))
                return FillMode::Both;
            return std::nullopt;
        };
        auto const play_state = [](std::string_view word) -> std::optional<bool> {
            if (ascii_ci_equals(word, "running"))
                return false;
            if (ascii_ci_equals(word, "paused"))
                return true;
            return std::nullopt;
        };
        auto const composition = [](std::string_view word) -> std::optional<CompositeOperation> {
            if (ascii_ci_equals(word, "replace"))
                return CompositeOperation::Replace;
            if (ascii_ci_equals(word, "add"))
                return CompositeOperation::Add;
            if (ascii_ci_equals(word, "accumulate"))
                return CompositeOperation::Accumulate;
            return std::nullopt;
        };
        auto const animation_name = [](Values const& item) -> std::optional<std::optional<std::string>> {
            if (item.size() != 1)
                return std::nullopt;
            Token const* const token = item[0]->is_token() ? &item[0]->token() : nullptr;
            if (token && token->type == Token::Type::String)
                return std::optional<std::string>(token->value);
            if (!token || token->type != Token::Type::Ident || !is_custom_ident(token->value))
                return std::nullopt;
            if (ascii_ci_equals(token->value, "none"))
                return std::optional<std::string> {};
            return std::optional<std::string>(token->value);
        };
        // One list into a copy of the style's lists, all or nothing.
        auto const animation_list = [&](auto member, auto&& parse) {
            using Item = typename std::remove_reference_t<decltype(std::declval<AnimationLists&>().*member)>::value_type;
            std::vector<Item> list;
            for (Values const& item : items) {
                std::optional<Item> parsed = parse(item);
                if (!parsed)
                    return;
                list.push_back(std::move(*parsed));
            }
            AnimationLists lists = animation_lists_of(style.animation);
            lists.*member = std::move(list);
            style.animation = std::make_shared<AnimationLists const>(std::move(lists));
        };
        auto const transition_list = [&](auto member, auto&& parse) {
            using Item = typename std::remove_reference_t<decltype(std::declval<TransitionLists&>().*member)>::value_type;
            std::vector<Item> list;
            for (Values const& item : items) {
                std::optional<Item> parsed = parse(item);
                if (!parsed)
                    return;
                list.push_back(std::move(*parsed));
            }
            TransitionLists lists = style.transition ? *style.transition : TransitionLists {};
            lists.*member = std::move(list);
            style.transition = std::make_shared<TransitionLists const>(std::move(lists));
        };
        auto const single = [](Values const& item, auto&& parse) -> decltype(parse(*item[0])) {
            if (item.size() != 1)
                return std::nullopt;
            return parse(*item[0]);
        };
        auto const keyword = [&](auto&& words) {
            return [&one_ident, words](Values const& item) -> decltype(words(std::string_view())) {
                std::optional<std::string_view> const word = one_ident(item);
                if (!word)
                    return std::nullopt;
                return words(*word);
            };
        };

        if (name == "animation-name") {
            animation_list(&AnimationLists::names, animation_name);
            return true;
        }
        if (name == "animation-duration") {
            animation_list(&AnimationLists::durations, [&](Values const& item) -> std::optional<std::optional<double>> {
                if (std::optional<std::string_view> const word = one_ident(item); word && ascii_ci_equals(*word, "auto"))
                    return std::optional<double> {};
                std::optional<double> const time = single(item, non_negative_time);
                if (!time)
                    return std::nullopt;
                return std::optional<double>(*time);
            });
            return true;
        }
        if (name == "animation-timing-function") {
            animation_list(&AnimationLists::timing_functions, easing_of);
            return true;
        }
        if (name == "animation-delay") {
            animation_list(&AnimationLists::delays, [&](Values const& item) { return single(item, parse_time); });
            return true;
        }
        if (name == "animation-iteration-count") {
            animation_list(&AnimationLists::iteration_counts, [&](Values const& item) { return single(item, iteration_count); });
            return true;
        }
        if (name == "animation-direction") {
            animation_list(&AnimationLists::directions, keyword(direction));
            return true;
        }
        if (name == "animation-fill-mode") {
            animation_list(&AnimationLists::fill_modes, keyword(fill_mode));
            return true;
        }
        if (name == "animation-play-state") {
            animation_list(&AnimationLists::paused, keyword(play_state));
            return true;
        }
        if (name == "animation-composition") {
            animation_list(&AnimationLists::compositions, keyword(composition));
            return true;
        }
        if (name == "animation-timeline") {
            animation_list(&AnimationLists::timelines, [&](Values const& item) { return parse_timeline_ref(item); });
            return true;
        }
        if (name == "animation-range-start" || name == "animation-range-end") {
            bool const start = name == "animation-range-start";
            animation_list(start ? &AnimationLists::range_starts : &AnimationLists::range_ends,
                [&](Values const& item) { return parse_range_edge(item, start ? 0.0f : 100.0f); });
            return true;
        }
        if (name == "animation-range") {
            // [ <'animation-range-start'> <'animation-range-end'>? ]#: a range
            // name alone stands for both ends of it.
            std::vector<TimelineRange> starts;
            std::vector<TimelineRange> ends;
            for (Values const& item : items) {
                std::optional<std::pair<TimelineRange, TimelineRange>> found;
                for (std::size_t split = 1; split <= item.size() && !found; ++split) {
                    Values const first(item.begin(), item.begin() + static_cast<std::ptrdiff_t>(split));
                    Values const second(item.begin() + static_cast<std::ptrdiff_t>(split), item.end());
                    std::optional<TimelineRange> const from = parse_range_edge(first, 0);
                    if (!from)
                        continue;
                    if (second.empty()) {
                        TimelineRange to { from->name, LengthPercent::percent_of(100) };
                        if (from->name == TimelineRange::Name::Normal && first.size() == 1 && !is_ident(first[0], "normal"))
                            to = TimelineRange { TimelineRange::Name::Normal, LengthPercent::percent_of(100) };
                        found = std::pair { *from, to };
                    } else if (std::optional<TimelineRange> const to = parse_range_edge(second, 100)) {
                        found = std::pair { *from, *to };
                    }
                }
                if (!found)
                    return true;
                starts.push_back(found->first);
                ends.push_back(found->second);
            }
            AnimationLists lists = animation_lists_of(style.animation);
            lists.range_starts = std::move(starts);
            lists.range_ends = std::move(ends);
            style.animation = std::make_shared<AnimationLists const>(std::move(lists));
            return true;
        }
        if (name == "animation") {
            // <single-animation>#: each part once, in any order; the first
            // time is the duration and the second the delay; a keyword
            // another longhand takes goes to it before it can be a name.
            AnimationLists lists;
            lists.names.clear();
            lists.durations.clear();
            lists.timing_functions.clear();
            lists.delays.clear();
            lists.iteration_counts.clear();
            lists.directions.clear();
            lists.fill_modes.clear();
            lists.paused.clear();
            lists.compositions.clear();
            for (Values const& item : items) {
                std::optional<std::optional<std::string>> name_part;
                std::optional<std::optional<double>> duration;
                std::optional<Easing> easing;
                std::optional<double> delay;
                std::optional<double> count;
                std::optional<PlaybackDirection> dir;
                std::optional<FillMode> fill;
                std::optional<bool> paused;
                for (ComponentValue const* part : item) {
                    if (std::optional<double> const time = parse_time(*part)) {
                        if (!duration) {
                            if (*time < 0 && !part->is_function())
                                return true;
                            duration = std::optional<double>(std::max(0.0, *time));
                            continue;
                        }
                        if (!delay) {
                            delay = time;
                            continue;
                        }
                        return true;
                    }
                    if (part->is_token(Token::Type::Ident)) {
                        std::string_view const word = part->token().value;
                        if (!easing) {
                            if (std::optional<Easing> const parsed = parse_easing({ *part })) {
                                easing = parsed;
                                continue;
                            }
                        }
                        if (!count && ascii_ci_equals(word, "infinite")) {
                            count = std::numeric_limits<double>::infinity();
                            continue;
                        }
                        if (!dir) {
                            if (std::optional<PlaybackDirection> const parsed = direction(word)) {
                                dir = parsed;
                                continue;
                            }
                        }
                        if (!fill) {
                            if (std::optional<FillMode> const parsed = fill_mode(word)) {
                                fill = parsed;
                                continue;
                            }
                        }
                        if (!paused) {
                            if (std::optional<bool> const parsed = play_state(word)) {
                                paused = parsed;
                                continue;
                            }
                        }
                        // A keyword no other part took is the name; `none`
                        // is the fill mode when that was not given yet, and
                        // else no animation.
                        if (!name_part) {
                            if (std::optional<std::optional<std::string>> const parsed = animation_name({ part })) {
                                name_part = parsed;
                                continue;
                            }
                        }
                        return true;
                    }
                    if (!easing && part->is_function()) {
                        if (std::optional<Easing> const parsed = parse_easing({ *part })) {
                            easing = parsed;
                            continue;
                        }
                    }
                    if (!count) {
                        if (std::optional<double> const parsed = iteration_count(*part)) {
                            count = parsed;
                            continue;
                        }
                    }
                    if (!name_part && part->is_token(Token::Type::String)) {
                        name_part = std::optional<std::string>(part->token().value);
                        continue;
                    }
                    return true;
                }
                lists.names.push_back(name_part.value_or(std::nullopt));
                lists.durations.push_back(duration.value_or(std::nullopt));
                lists.timing_functions.push_back(easing.value_or(Easing::ease()));
                lists.delays.push_back(delay.value_or(0));
                lists.iteration_counts.push_back(count.value_or(1));
                lists.directions.push_back(dir.value_or(PlaybackDirection::Normal));
                lists.fill_modes.push_back(fill.value_or(FillMode::None));
                lists.paused.push_back(paused.value_or(false));
                lists.compositions.push_back(CompositeOperation::Replace);
            }
            style.animation = std::make_shared<AnimationLists const>(std::move(lists));
            return true;
        }
        auto const property_name = [&](Values const& item) -> std::optional<std::string> {
            std::optional<std::string_view> const word = one_ident(item);
            if (!word || !is_custom_ident(*word) || ascii_ci_equals(*word, "none"))
                return std::nullopt;
            return word->starts_with("--") ? std::string(*word) : lowercase_name(*word);
        };
        if (name == "transition-property") {
            if (items.size() == 1) {
                if (std::optional<std::string_view> const word = one_ident(items[0]); word && ascii_ci_equals(*word, "none")) {
                    TransitionLists lists = style.transition ? *style.transition : TransitionLists {};
                    lists.properties.clear();
                    style.transition = std::make_shared<TransitionLists const>(std::move(lists));
                    return true;
                }
            }
            transition_list(&TransitionLists::properties, property_name);
            return true;
        }
        if (name == "transition-duration") {
            transition_list(&TransitionLists::durations, [&](Values const& item) { return single(item, non_negative_time); });
            return true;
        }
        if (name == "transition-timing-function") {
            transition_list(&TransitionLists::timing_functions, easing_of);
            return true;
        }
        if (name == "transition-delay") {
            transition_list(&TransitionLists::delays, [&](Values const& item) { return single(item, parse_time); });
            return true;
        }
        if (name == "transition-behavior") {
            transition_list(&TransitionLists::allow_discrete, keyword([](std::string_view word) -> std::optional<bool> {
                if (ascii_ci_equals(word, "normal"))
                    return false;
                if (ascii_ci_equals(word, "allow-discrete"))
                    return true;
                return std::nullopt;
            }));
            return true;
        }
        if (name == "transition") {
            // <single-transition>#: a property (or none, alone, in the last
            // item only), two times, an easing and a behavior, any order.
            TransitionLists lists;
            lists.properties.clear();
            lists.durations.clear();
            lists.timing_functions.clear();
            lists.delays.clear();
            lists.allow_discrete.clear();
            bool none = false;
            for (std::size_t i = 0; i < items.size(); ++i) {
                std::optional<std::string> property;
                bool named_none = false;
                std::optional<double> duration;
                std::optional<double> delay;
                std::optional<Easing> easing;
                std::optional<bool> behavior;
                for (ComponentValue const* part : items[i]) {
                    if (std::optional<double> const time = parse_time(*part)) {
                        if (!duration) {
                            if (*time < 0 && !part->is_function())
                                return true;
                            duration = std::max(0.0, *time);
                        } else if (!delay) {
                            delay = time;
                        } else {
                            return true;
                        }
                        continue;
                    }
                    if (!easing) {
                        if (std::optional<Easing> const parsed = parse_easing({ *part })) {
                            easing = parsed;
                            continue;
                        }
                    }
                    if (part->is_token(Token::Type::Ident)) {
                        std::string_view const word = part->token().value;
                        if (!behavior && (ascii_ci_equals(word, "normal") || ascii_ci_equals(word, "allow-discrete"))) {
                            behavior = ascii_ci_equals(word, "allow-discrete");
                            continue;
                        }
                        if (!property && !named_none) {
                            if (ascii_ci_equals(word, "none")) {
                                named_none = true;
                                continue;
                            }
                            if (is_custom_ident(word)) {
                                property = lowercase_name(word);
                                continue;
                            }
                        }
                    }
                    return true;
                }
                if (named_none) {
                    if (items.size() > 1)
                        return true; // none only on its own
                    none = true;
                } else {
                    lists.properties.push_back(property.value_or("all"));
                }
                lists.durations.push_back(duration.value_or(0));
                lists.timing_functions.push_back(easing.value_or(Easing::ease()));
                lists.delays.push_back(delay.value_or(0));
                lists.allow_discrete.push_back(behavior.value_or(false));
            }
            if (none)
                lists.properties.clear();
            style.transition = std::make_shared<TransitionLists const>(std::move(lists));
            return true;
        }
        return false;
    }
};

std::optional<double> time_in_ms(ComponentValue const& value) { return Resolver::parse_time(value); }

namespace {

// The html root among the document's children and the first body among its:
// the viewport's overflow and the principal writing mode are taken from them.
struct RootAndBody {
    dom::Element const* root = nullptr;
    dom::Element const* body = nullptr;
    bool operator==(RootAndBody const&) const = default;
};

RootAndBody root_and_body(dom::Document const& document)
{
    RootAndBody found;
    for (dom::Node const* child : document.children()) {
        if (!child->is_element() || !static_cast<dom::Element const*>(child)->is_html("html"))
            continue;
        found.root = static_cast<dom::Element const*>(child);
        for (dom::Node const* grandchild : child->children()) {
            if (grandchild->is_element() && static_cast<dom::Element const*>(grandchild)->is_html("body")) {
                found.body = static_cast<dom::Element const*>(grandchild);
                break;
            }
        }
        break;
    }
    return found;
}

// What the root and body give the viewport, written onto their styles once
// everything has inherited from them as the cascade left them.
void settle_root_and_body(StyleMap& map, RootAndBody const& pair)
{
    if (!pair.root)
        return;
    auto const html_it = map.find(pair.root);
    if (html_it == map.end())
        return;
    auto const body_it = pair.body ? map.find(pair.body) : map.end();
    // CSS 2.1 §11.1.1: the root's overflow applies to the viewport, and when
    // the root's is visible, body's does instead — and the element it was
    // taken from is then visible itself, so body still lets margins through
    // and keeps no floats of its own.
    if (html_it->second.overflow != Overflow::Visible) {
        html_it->second.viewport_overflow_x = html_it->second.overflow_x;
        html_it->second.viewport_overflow_y = html_it->second.overflow_y;
        html_it->second.overflow = Overflow::Visible;
        html_it->second.overflow_x = Overflow::Visible;
        html_it->second.overflow_y = Overflow::Visible;
    } else if (body_it != map.end()) {
        html_it->second.viewport_overflow_x = body_it->second.overflow_x;
        html_it->second.viewport_overflow_y = body_it->second.overflow_y;
        body_it->second.overflow = Overflow::Visible;
        body_it->second.overflow_x = Overflow::Visible;
        body_it->second.overflow_y = Overflow::Visible;
    }
    // css-writing-modes-4 §3.1: the document's principal writing mode is
    // the root's, except that an HTML root with a body child takes its used
    // writing-mode and direction from that body instead. The computed
    // values are left alone — everything has already inherited from them —
    // so this settles only the mode the page is laid out in, and it is what
    // keeps a `body { writing-mode: vertical-rl }` from standing sideways
    // inside an upright root.
    if (body_it != map.end()) {
        html_it->second.writing_mode = body_it->second.writing_mode;
        html_it->second.direction = body_it->second.direction;
    }
}

bool same_counter_ops(std::shared_ptr<CounterOps const> const& a, std::shared_ptr<CounterOps const> const& b)
{
    if (!a || a->empty())
        return !b || b->empty();
    return b && *a == *b;
}

// Whether a box's generated content takes part in the counters and the
// quotation marks, which run through the whole document in tree order.
bool generated_counts(ComputedStyle const& style)
{
    if (!style.generated)
        return false;
    for (std::optional<GeneratedBox> const* box : { &style.generated->before, &style.generated->after }) {
        if (!*box)
            continue;
        ComputedStyle const& pseudo = (*box)->style;
        if (pseudo.counter_reset || pseudo.counter_increment || pseudo.counter_set || pseudo.display == Display::ListItem)
            return true;
        for (ContentItem const& item : pseudo.content.items) {
            if (item.kind != ContentItem::Kind::String && item.kind != ContentItem::Kind::Attr)
                return true;
        }
        if (pseudo.content.alt) {
            for (ContentItem const& item : *pseudo.content.alt) {
                if (item.kind != ContentItem::Kind::String && item.kind != ContentItem::Kind::Attr)
                    return true;
            }
        }
    }
    return false;
}

// Whether a style does counter work of its own or reads the counters.
bool numbers_itself(ComputedStyle const& style)
{
    return (style.counter_reset && !style.counter_reset->empty())
        || (style.counter_increment && !style.counter_increment->empty())
        || (style.counter_set && !style.counter_set->empty()) || style.display == Display::ListItem
        || generated_counts(style);
}

// Two styles of one element whose counter work, and whose reading of the
// counters, is the same: with everything before it in tree order unchanged,
// the counters it sees and leaves behind are the ones it saw and left.
bool same_counter_work(ComputedStyle const& before, ComputedStyle const& after)
{
    return same_counter_ops(before.counter_reset, after.counter_reset)
        && same_counter_ops(before.counter_increment, after.counter_increment)
        && same_counter_ops(before.counter_set, after.counter_set)
        && (before.display == Display::ListItem) == (after.display == Display::ListItem)
        && !generated_counts(before) && !generated_counts(after);
}

// Brings a kept map up to date in place, walking only where the style marks
// say something changed since `since`. A change it cannot bound stops it,
// with the reason, and the caller computes everything instead.
std::string describe(dom::Element const& element);

// Why an update computed an element: the change that started the chain it
// was computed in (its origin), and how the chain came to it.
enum class RestyleWhy : std::uint8_t {
    New, // it had no style: a new element
    MarkedSubtree, // inserted, or slotted somewhere else
    HostSheets, // its shadow tree's sheets changed
    ShadowSheets, // in a shadow tree whose sheets changed
    EmptinessInside, // its children changed where :empty is read above the subject
    ChildrenAll, // a sibling came or went, read inside any element
    NthOf, // a sibling's own change, through `of S`
    SlotSibling, // a sibling slotted beside it changed, through `of S`
    AnchorAll, // a :has() anchor whose subjects name nothing
    AnchorSiblings, // after an anchor, through + or ~
    ReadsPlaces, // a sibling came or changed, and its inside reads its place
    OwnMark, // its own attributes or state changed
    Forced, // something inside it changed that it reads (:has(), its direction)
    Animated, // an animation or transition moved
    Inherited, // its parent's inherited values changed
    ParentSubtree, // its parent asked for everything in it
    InheritsExplicitly, // its parent was computed, and it inherits a value explicitly
    Reached, // a feature an ancestor gained or lost reaches it
    PlacesMoved, // a sibling came or went
    AfterArrival, // after a new sibling
    Emptiness, // its children changed and :empty is read
    BesideChange, // after a sibling whose change reaches it
    Count,
};

constexpr std::string_view restyle_why_names[] = {
    "new", "marked-subtree", "host-sheets", "shadow-sheets", "emptiness-inside", "children-all", "nth-of", "slot-sibling",
    "anchor-all", "anchor-siblings", "reads-places", "own", "forced", "animated", "inherited",
    "parent-subtree", "inherits-explicitly", "reached", "places-moved", "after-arrival", "emptiness", "beside-change",
};
static_assert(std::size(restyle_why_names) == static_cast<std::size_t>(RestyleWhy::Count));

// How a chain reaches an element from its origin: these carry the origin
// down; every other reason starts a chain of its own.
constexpr bool restyle_why_spreads(RestyleWhy why)
{
    return why == RestyleWhy::Inherited || why == RestyleWhy::ParentSubtree || why == RestyleWhy::InheritsExplicitly
        || why == RestyleWhy::Reached;
}

// What one update computed, by origin and by how the chain came to each
// element, with how many came out as they were (a trace's).
struct RestyleCensus {
    struct Origin {
        dom::Element const* element = nullptr;
        RestyleWhy why = RestyleWhy::Count;
        std::string detail;
    };
    struct OriginCount {
        RestyleWhy why = RestyleWhy::Count;
        std::string detail;
        std::size_t computed = 0;
        std::size_t same = 0;
    };
    static constexpr std::size_t kinds = static_cast<std::size_t>(RestyleWhy::Count);
    Origin const* current = nullptr; // the chain being walked under
    std::unordered_map<dom::Element const*, OriginCount> origins;
    std::array<std::array<std::size_t, kinds>, kinds> computed {};
    std::array<std::array<std::size_t, kinds>, kinds> same {};
    std::size_t marked_self = 0, marked_children = 0, marked_subtree = 0, marked_animated = 0, removed = 0;
    std::size_t has_walks = 0, has_walks_spared = 0; // changes walked up for :has(), and those found unable to turn one

    void count(Origin const& origin, RestyleWhy why, bool came_out_same)
    {
        auto const o = static_cast<std::size_t>(origin.why);
        auto const w = static_cast<std::size_t>(why);
        ++computed[o][w];
        same[o][w] += came_out_same ? 1 : 0;
        OriginCount& entry = origins[origin.element];
        if (entry.computed == 0) {
            entry.why = origin.why;
            entry.detail = origin.detail;
        }
        ++entry.computed;
        entry.same += came_out_same ? 1 : 0;
    }

    void print(std::size_t total, std::size_t forced, std::size_t forced_subtrees, std::string_view has_reads) const
    {
        std::size_t all_same = 0;
        for (auto const& row : same) {
            for (std::size_t const n : row)
                all_same += n;
        }
        std::string text = "restyle census: " + std::to_string(total) + " computed, " + std::to_string(all_same) + " came out the same; marked self "
            + std::to_string(marked_self) + " children " + std::to_string(marked_children) + " subtree " + std::to_string(marked_subtree)
            + " animated " + std::to_string(marked_animated) + " removed " + std::to_string(removed) + " forced " + std::to_string(forced)
            + " anchors " + std::to_string(forced_subtrees) + "; :has() walks " + std::to_string(has_walks) + " spared "
            + std::to_string(has_walks_spared) + std::string(has_reads) + "\n";
        for (std::size_t o = 0; o < kinds; ++o) {
            for (std::size_t w = 0; w < kinds; ++w) {
                if (computed[o][w] == 0)
                    continue;
                text += "restyle why: " + std::string(restyle_why_names[o]) + "/" + std::string(restyle_why_names[w]) + " "
                    + std::to_string(computed[o][w]) + " same " + std::to_string(same[o][w]) + "\n";
            }
        }
        std::vector<std::pair<dom::Element const*, OriginCount const*>> ranked;
        for (auto const& [element, entry] : origins)
            ranked.emplace_back(element, &entry);
        std::sort(ranked.begin(), ranked.end(), [](auto const& a, auto const& b) { return a.second->computed > b.second->computed; });
        for (std::size_t i = 0; i < ranked.size() && i < 4; ++i) {
            OriginCount const& entry = *ranked[i].second;
            if (entry.computed < 20)
                break;
            text += "restyle origin: " + std::to_string(entry.computed) + " (same " + std::to_string(entry.same) + ") "
                + std::string(restyle_why_names[static_cast<std::size_t>(entry.why)]) + (entry.detail.empty() ? "" : " [" + entry.detail + "]") + " "
                + (ranked[i].first ? describe(*ranked[i].first).substr(0, 160) : std::string("(document)")) + "\n";
        }
        std::cerr << text;
    }
};

struct Updater {
    Resolver& resolver;
    StyleUses const& uses;
    StyleRecord& record;
    std::uint32_t since;
    // Elements with a change somewhere inside them that their own style
    // reads: their direction taken from their own text, or — when a :has()
    // is tested on the subject — whether something inside them matches it.
    std::unordered_set<dom::Element const*> forced;
    // Elements a :has() above some rule's subject is tested on, with a
    // change inside them: what they hold is computed again.
    std::unordered_set<dom::Element const*> forced_subtrees;
    // Those whose direction what is inside may have turned, where a rule
    // asks for :dir(): it is that of most of what they hold as well.
    std::unordered_set<dom::Element const*> turned_directions;
    std::size_t computed = 0;
    std::string_view bail;
    bool root_or_body_computed = false;
    // Whether what changed can move a box: an element came or went, or one
    // computed again differs in more than what is painted. Else
    // `repainted` names the elements whose paint alone changed.
    bool layout = false;
    std::vector<dom::Element const*> repainted;
    // Every element computed again whose style is not what it was, or that
    // had none (RestyleOutcome::changed).
    std::vector<dom::Element const*> styles_changed;
    // An element's part in the counters or the quotation marks changed:
    // they are walked again over the whole document once the update is done.
    bool counters_owed = false;
    // The first element that moved boxes, and the field, for a trace.
    dom::Element const* moved = nullptr;
    std::string_view moved_field;
    int traced_count = 0;

    // What is asked of an element: nothing; itself (its inherited values,
    // what it inherits explicitly or what an ancestor's change reaches may
    // have changed); itself as its own attributes changed, which reaches as
    // far as the features the selectors test elsewhere say; or itself and
    // everything in it.
    enum class Redo : std::uint8_t {
        None,
        Self,
        Own,
        Subtree,
    };

    // The reaches of the ancestors' changes still being walked under.
    using Reaching = std::vector<RuleSet::Reach const*>;


    // Whether an element bears a feature (a reach key).
    static bool bears(dom::Element const& element, std::string const& key)
    {
        if (key.empty())
            return true;
        if (key.front() == '[') {
            for (dom::Attr const& attribute : element.attributes()) {
                if ("[" + RuleSet::lowercased(attribute.qualified_name()) == key)
                    return true;
            }
            return false;
        }
        if (key.front() == '#') {
            dom::Attr const* const id = element.find_attribute("id");
            return id && "#" + RuleSet::lowercased(id->value) == key;
        }
        if (key.front() == '.') {
            dom::Attr const* const classes = element.find_attribute("class");
            bool found = false;
            if (classes) {
                Resolver::for_each_class(classes->value, [&](std::string_view word) {
                    found = found || "." + RuleSet::lowercased(word) == key;
                });
            }
            return found;
        }
        return RuleSet::lowercased(element.local_name()) == key;
    }

    // Whether an element is among what the reaches name.
    static bool reached(dom::Element const& element, Reaching const& reaching)
    {
        if (reaching.empty())
            return false;
        for (RuleSet::Reach const* reach : reaching) {
            if (reach->any)
                return true;
        }
        auto const named = [&](std::string const& key) {
            for (RuleSet::Reach const* reach : reaching) {
                if (!reach->subjects.contains(key))
                    continue;
                auto const more = reach->also.find(key);
                if (more == reach->also.end())
                    return true;
                for (std::vector<std::string> const& each : more->second) {
                    if (std::all_of(each.begin(), each.end(), [&](std::string const& other) { return bears(element, other); }))
                        return true;
                }
            }
            return false;
        };
        if (named(RuleSet::lowercased(element.local_name())))
            return true;
        bool found = false;
        for (dom::Attr const& attribute : element.attributes()) {
            std::string const lower = RuleSet::lowercased(attribute.qualified_name());
            if (named("[" + lower))
                return true;
            if (lower == "id" && named("#" + RuleSet::lowercased(attribute.value)))
                return true;
            if (lower == "class") {
                Resolver::for_each_class(attribute.value, [&](std::string_view word) {
                    found = found || named("." + RuleSet::lowercased(word));
                });
                if (found)
                    return true;
            }
        }
        return false;
    }

    // The key a written feature is filed under in the set's reaches.
    static std::string reach_key(std::string const& feature)
    {
        if (feature.starts_with("["))
            return RuleSet::lowercased(feature.substr(0, feature.find('=')));
        return RuleSet::lowercased(feature);
    }

    bool changed(std::uint32_t stamp) const { return stamp >= since; }

    // Whether the element matches an anchor but for its :has(): only the
    // anchors filed under its id, its classes and its name are tested, and
    // those filed under nothing.
    bool is_has_anchor(dom::Element const& element) const
    {
        RuleSet const& set = resolver.set;
        auto const any = [&element](std::vector<CompoundSelector const*> const& anchors) {
            for (CompoundSelector const* anchor : anchors) {
                if (matches_compound_but_has(*anchor, element))
                    return true;
            }
            return false;
        };
        if (any(set.has_anchors_unfiled))
            return true;
        if (set.has_anchors_filed.empty())
            return false;
        auto const filed = [&](std::string const& key) {
            auto const found = set.has_anchors_filed.find(key);
            return found != set.has_anchors_filed.end() && any(found->second);
        };
        if (filed("t" + RuleSet::lowercased(element.local_name())))
            return true;
        bool found = false;
        for (dom::Attr const& attribute : element.attributes()) {
            std::string const lower = RuleSet::lowercased(attribute.qualified_name());
            if (lower == "id" && filed("#" + RuleSet::lowercased(attribute.value)))
                return true;
            if (lower == "class") {
                Resolver::for_each_class(attribute.value, [&](std::string_view word) {
                    found = found || filed("." + RuleSet::lowercased(word));
                });
                if (found)
                    return true;
            }
        }
        return false;
    }

    // Whether a :has() of the anchors the element matches answers otherwise
    // than when it was last asked (StyleRecord::has_answers): only then can a
    // change inside it have turned what it anchors. Unknown answers have.
    bool has_turned(dom::Element const& element)
    {
        auto const started = std::chrono::steady_clock::now();
        struct Account {
            std::chrono::steady_clock::time_point started;
            ~Account() { g_has_turned_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(); }
        } const account { started };
        // Asked already in this update (from another change below it).
        if (auto const asked = record.has_answers.find(&element); asked != record.has_answers.end() && asked->second.at == record.read_at)
            return asked->second.turned;
        RuleSet const& set = resolver.set;
        std::vector<std::pair<void const*, bool>> now;
        bool above = false;
        auto const take = [&](std::vector<CompoundSelector const*> const& anchors) {
            for (CompoundSelector const* anchor : anchors) {
                if (!matches_compound_but_has(*anchor, element))
                    continue;
                // An anchor that names something is one the restyle always
                // computed again below (as before); only one that names
                // nothing — every element, which made the update whole — is
                // asked whether its answer turned.
                if (set.has_anchors_above.contains(anchor)
                    || std::any_of(anchor->simples.begin(), anchor->simples.end(), [](SimpleSelector const& simple) { return !contains_has(simple); }))
                    above = true;
                for (SimpleSelector const& simple : anchor->simples) {
                    if (contains_has(simple))
                        now.emplace_back(&simple, matches_simple_selector(simple, element));
                }
            }
        };
        take(set.has_anchors_unfiled);
        auto const filed = [&](std::string const& key) {
            if (auto const found = set.has_anchors_filed.find(key); found != set.has_anchors_filed.end())
                take(found->second);
        };
        filed("t" + RuleSet::lowercased(element.local_name()));
        for (dom::Attr const& attribute : element.attributes()) {
            std::string const lower = RuleSet::lowercased(attribute.qualified_name());
            if (lower == "id")
                filed("#" + RuleSet::lowercased(attribute.value));
            else if (lower == "class")
                Resolver::for_each_class(attribute.value, [&](std::string_view word) { filed("." + RuleSet::lowercased(word)); });
        }
        StyleRecord::HasAnswers& kept = record.has_answers[&element];
        // An answer kept from before the element came (or came again) is
        // another element's, its address since reused: so is one kept with
        // another style entry, an element inside a subtree that came.
        auto const entry = resolver.map.find(&element);
        void const* const style = entry != resolver.map.end() ? static_cast<void const*>(&entry->second) : nullptr;
        bool const known = kept.at != 0 && element.style_marks().subtree < kept.at && kept.style == style && style != nullptr;
        kept.style = style;
        bool const turned = above || !known || kept.answers != now;
        kept.at = record.read_at;
        kept.answers = std::move(now);
        kept.turned = turned;
        return turned;
    }

    // What a change inside an anchor reaches below it, for every anchor the
    // element matches but for its :has(): the subjects of the selectors
    // they anchor, or — `any` — everything in it. Asked once an element.
    struct AnchorReach {
        bool any = false;
        std::vector<RuleSet::Reach const*> reaches;
    };
    std::unordered_map<dom::Element const*, AnchorReach> anchor_reaches;
    RestyleCensus census;
    // Whether an element that left the tree in this update bore what a
    // :has() argument reads, or can be matched by one whatever it bore.
    bool removals_turn_has = false;
    AnchorReach const& anchor_reach(dom::Element const& element)
    {
        auto const [entry, fresh] = anchor_reaches.try_emplace(&element);
        if (!fresh)
            return entry->second;
        AnchorReach& out = entry->second;
        RuleSet const& set = resolver.set;
        auto const take = [&](std::vector<CompoundSelector const*> const& anchors) {
            for (CompoundSelector const* anchor : anchors) {
                if (out.any || !matches_compound_but_has(*anchor, element))
                    continue;
                auto const found = set.has_anchor_reach.find(anchor);
                if (found == set.has_anchor_reach.end() || found->second.any)
                    out.any = true;
                else
                    out.reaches.push_back(&found->second);
            }
        };
        take(set.has_anchors_unfiled);
        auto const filed = [&](std::string const& key) {
            if (auto const found = set.has_anchors_filed.find(key); found != set.has_anchors_filed.end())
                take(found->second);
        };
        filed("t" + RuleSet::lowercased(element.local_name()));
        for (dom::Attr const& attribute : element.attributes()) {
            std::string const lower = RuleSet::lowercased(attribute.qualified_name());
            if (lower == "id")
                filed("#" + RuleSet::lowercased(attribute.value));
            else if (lower == "class")
                Resolver::for_each_class(attribute.value, [&](std::string_view word) { filed("." + RuleSet::lowercased(word)); });
        }
        return out;
    }

    // An element a :has() starting beside it may be tested on, with a change
    // after it among its siblings: itself again, and what it holds when it
    // is an anchor.
    void force_sibling_reader(dom::Element const& element)
    {
        if (!forced.insert(&element).second)
            return;
        if (is_has_anchor(element)) {
            forced_subtrees.insert(&element);
            // Its answers as they stand now are the ones its subtree is
            // computed with: kept for the next change below it.
            (void)has_turned(element);
        }
    }

    // The elements before `node` among its siblings in the tree (where
    // selectors look for siblings; a slot shows them in another order), as
    // far back as the arguments' leading `+` reach, or all of them.
    void force_readers_before(dom::Node const& node)
    {
        std::size_t left = uses.has_sibling_reach;
        for (dom::Node const* sibling = node.previous_sibling(); sibling && left > 0; sibling = sibling->previous_sibling()) {
            if (!sibling->is_element())
                continue;
            force_sibling_reader(static_cast<dom::Element const&>(*sibling));
            if (uses.has_sibling_reach != StyleUses::every_sibling)
                --left;
        }
    }

    // Whether a feature in a list of an element's (selector_features) is
    // one a :has() argument tests.
    bool names_has_key(std::vector<std::string> const& features) const
    {
        for (std::string const& feature : features) {
            if (resolver.set.has_reads.keys.contains(reach_key(feature)))
                return true;
        }
        return false;
    }

    // Whether an element in a subtree bears a feature or a type a :has()
    // argument tests.
    bool bears_has_key(dom::Node const& node) const
    {
        RuleSet::HasReads const& reads = resolver.set.has_reads;
        std::vector<dom::Node const*> pending { &node };
        while (!pending.empty()) {
            dom::Node const* const at = pending.back();
            pending.pop_back();
            if (at->is_element()) {
                auto const& element = static_cast<dom::Element const&>(*at);
                if (reads.types && reads.keys.contains(RuleSet::lowercased(element.local_name())))
                    return true;
                if (auto const features = resolver.selector_features(element); features && names_has_key(*features))
                    return true;
            }
            for (dom::Node const* child : at->children())
                pending.push_back(child);
        }
        return false;
    }

    // Whether a node marked to be computed whole came with all it holds:
    // an element with no kept style (inserted, or slotted somewhere else),
    // or a shadow root, whose tree's sheets changed and which no :has()
    // outside it looks into.
    bool arrived_whole(dom::Node const& node) const
    {
        return !node.is_element() || !resolver.map.contains(static_cast<dom::Element const*>(&node));
    }

    // Whether what changed at a node can turn what a :has() answers: an
    // element that came with a feature an argument tests, or wherever an
    // argument can match an element by none; one that left the same way
    // (removals_turn_has); places, siblings or emptiness, where arguments
    // read them; an element's own feature that an argument tests.
    // Anything else an argument reads, any change may turn.
    bool may_turn_has(dom::Node const& node, dom::Node::StyleMarks const& marks) const
    {
        if (!uses.has)
            return false;
        RuleSet::HasReads const& reads = resolver.set.has_reads;
        if (reads.other)
            return true;
        // (What is new is new whole: its own marks and its children's say
        // nothing more. A kept element marked to be computed whole, a
        // container whose size changed or one whose custom states changed,
        // is not new: its own marks and those inside it say what changed.)
        if (changed(marks.subtree) && arrived_whole(node))
            return reads.unkeyed || reads.places || reads.text || bears_has_key(node);
        if (changed(marks.children) && (reads.places || reads.text || removals_turn_has))
            return true;
        if (changed(marks.self) && node.is_element()) {
            auto const& element = static_cast<dom::Element const&>(node);
            auto const kept = resolver.map.find(&element);
            if (kept == resolver.map.end())
                return true;
            static std::vector<std::string> const none;
            std::vector<std::string> const& before = kept->second.selector_features ? *kept->second.selector_features : none;
            std::shared_ptr<std::vector<std::string> const> const now = resolver.selector_features(element);
            std::vector<std::string> const& after = now ? *now : none;
            std::vector<std::string> turned;
            std::set_symmetric_difference(before.begin(), before.end(), after.begin(), after.end(), std::back_inserter(turned));
            if (names_has_key(turned))
                return true;
        }
        return false;
    }

    void find_inside_readers(dom::Node const& node)
    {
        dom::Node::StyleMarks const& marks = node.style_marks();
        if (restyle_traced()) {
            census.marked_self += changed(marks.self) ? 1 : 0;
            census.marked_children += changed(marks.children) ? 1 : 0;
            census.marked_subtree += changed(marks.subtree) ? 1 : 0;
            census.marked_animated += changed(marks.animated) ? 1 : 0;
        }
        if (changed(marks.self) || changed(marks.children) || changed(marks.subtree)) {
            bool const turns_has = may_turn_has(node, marks);
            if (restyle_traced())
                census.has_walks += turns_has ? 1 : 0, census.has_walks_spared += turns_has || !uses.has ? 0 : 1;
            // A child that came or went answers `:has(+ x)` for every child
            // that stays (which one stood before it is not kept).
            if (turns_has && uses.has_siblings && changed(marks.children)) {
                for (dom::Node const* child : node.children()) {
                    if (child->is_element())
                        force_sibling_reader(static_cast<dom::Element const&>(*child));
                }
            }
            for (dom::Node const* up = &node; up; up = up->style_parent()) {
                if (turns_has && uses.has_siblings)
                    force_readers_before(*up);
                if (!up->is_element())
                    continue;
                auto const& element = static_cast<dom::Element const&>(*up);
                bool const turns_direction = dom::reads_direction_from_content(element);
                if (turns_has || turns_direction)
                    forced.insert(&element);
                // Its direction is that of all it holds that says nothing
                // else, and :dir() tells it of any of them.
                if (turns_direction && uses.directions)
                    turned_directions.insert(&element);
                // A change in the element itself turns no :has() tested on it.
                if (!turns_has || (up == &node && !changed(marks.children) && !changed(marks.subtree)))
                    continue;
                if (is_has_anchor(element) && has_turned(element))
                    forced_subtrees.insert(&element);
            }
        }
        // A new subtree is computed whole; what reads it from above was
        // found on the way up. In a kept one marked whole, what changed
        // inside may turn a :has() above it, and is looked for as anywhere.
        if ((changed(marks.subtree) && arrived_whole(node)) || !changed(marks.descendants))
            return;
        for (dom::Node const* child : dom::flat_children(node))
            find_inside_readers(*child);
    }

    // The style an element's children inherited from: its entry, but for
    // the root and body, whose entries carry what they gave the viewport.
    ComputedStyle const& kept_style(dom::Element const& element) const
    {
        if (&element == record.root && record.root_cascaded)
            return *record.root_cascaded;
        if (&element == record.body && record.body_cascaded)
            return *record.body_cascaded;
        return resolver.map.find(&element)->second;
    }

    bool subtree_numbers_itself(dom::Element const& element) const
    {
        std::vector<dom::Node const*> pending { &element };
        while (!pending.empty()) {
            dom::Node const* node = pending.back();
            pending.pop_back();
            if (node->is_element()) {
                auto const kept = resolver.map.find(static_cast<dom::Element const*>(node));
                if (kept != resolver.map.end() && numbers_itself(kept->second))
                    return true;
            }
            for (dom::Node const* child : dom::flat_children(*node))
                pending.push_back(child);
        }
        return false;
    }

    static bool inherited_differ(ComputedStyle const& before, ComputedStyle const& after)
    {
        return !Resolver::hand_down_the_same(before, after);
    }

    void run(dom::Document const& document)
    {
        // The styles of what left the tree go; one that took part in the
        // counters leaves the ones after it numbered otherwise.
        std::vector<dom::Document::StyleRemoval> const& removals = document.style_removals();
        for (auto it = removals.rbegin(); it != removals.rend() && it->at >= since; ++it) {
            auto const kept = resolver.map.find(it->element);
            if (kept == resolver.map.end())
                continue;
            if (numbers_itself(kept->second))
                counters_owed = true;
            if (uses.has && !removals_turn_has) {
                RuleSet::HasReads const& reads = resolver.set.has_reads;
                removals_turn_has = reads.other || reads.unkeyed || reads.places || reads.text || reads.types
                    || (kept->second.selector_features && names_has_key(*kept->second.selector_features));
            }
            resolver.map.erase(kept);
            layout = true;
            ++census.removed;
        }
        find_inside_readers(document);
        dom::Element const* root = nullptr;
        for (dom::Node const* child : document.children()) {
            if (!child->is_element())
                continue;
            if (root) {
                bail = "the document has more than one element child";
                return;
            }
            root = static_cast<dom::Element const*>(child);
        }
        if (root && resolver.map.contains(root))
            resolver.root_font_size = kept_style(*root).font_size, resolver.root_line = kept_style(*root).line_height,
            resolver.root_vertical = is_vertical(kept_style(*root).writing_mode);
        ComputedStyle initial;
        resolver.begin_with_preferences(initial);
        update_children(document, initial, Redo::None, false, {});
        if (!bail.empty() || !root_or_body_computed)
            return;
        // The root or body computed again: both go back to what the cascade
        // gave them, and give the viewport what they give it once more.
        if (record.root && record.root_cascaded)
            resolver.map.insert_or_assign(record.root, *record.root_cascaded);
        if (record.body && record.body_cascaded)
            resolver.map.insert_or_assign(record.body, *record.body_cascaded);
        settle_root_and_body(resolver.map, RootAndBody { record.root, record.body });
    }

    // Whether what is inside a child reads its place or its siblings, by
    // the features of the compounds that reach into it (StyleUses).
    bool reads_places_inside(dom::Element const& element) const
    {
        return uses.places_reach_any || named_by(element, uses.places_reach);
    }

    // Whether what is inside an element whose children changed reads its
    // emptiness.
    bool reads_emptiness_inside(dom::Element const& element) const
    {
        return uses.empty_reach_any || named_by(element, uses.empty_reach);
    }

    // Whether an element has one of the features (RuleSet's reach keys).
    static bool named_by(dom::Element const& element, std::unordered_set<std::string> const& keys)
    {
        if (keys.empty())
            return false;
        if (keys.contains(RuleSet::lowercased(element.local_name())))
            return true;
        for (dom::Attr const& attribute : element.attributes()) {
            std::string const lower = RuleSet::lowercased(attribute.qualified_name());
            if (keys.contains("[" + lower))
                return true;
            if (lower == "id" && keys.contains("#" + RuleSet::lowercased(attribute.value)))
                return true;
            if (lower == "class") {
                bool found = false;
                Resolver::for_each_class(attribute.value, [&](std::string_view word) {
                    if (!found && keys.contains("." + RuleSet::lowercased(word)))
                        found = true;
                });
                if (found)
                    return true;
            }
        }
        return false;
    }

    void update_children(dom::Node const& parent, ComputedStyle const& parent_style, Redo from_parent, bool parent_recomputed,
        Reaching const& reaching)
    {
        // Every child, when a child came or went or its text changed and the
        // selectors count places or look at siblings, or when a sibling's own
        // change reaches the others through `of S`.
        // The children here are the flat tree's: a host's are its shadow
        // root's, and a slot's the nodes of its host it was assigned. What
        // came or went among them is marked on the node that holds them in
        // the tree, and a shadow root whose tree's sheets changed says so
        // by being marked as new: everything in it is computed again.
        std::vector<dom::Node*> const& children = dom::flat_children(parent);
        dom::Node const* holder = &parent;
        if (parent.is_element()) {
            auto const& element = static_cast<dom::Element const&>(parent);
            if (dom::ShadowRoot const* const shadow = element.shadow_root())
                holder = shadow;
            else if (!element.assigned_nodes().empty() && !children.empty())
                holder = children.front()->parent();
        }
        bool all = from_parent == Redo::Subtree;
        RestyleWhy all_why = RestyleWhy::ParentSubtree; // for a trace
        if (!all && holder->is_shadow_root() && changed(holder->style_marks().subtree))
            all = true, all_why = RestyleWhy::ShadowSheets;
        // A child came or went: the places of the others, and what precedes
        // them, may have moved. In the tree such a change starts at the new
        // children and at the ones beside where one came or went (their
        // `siblings` mark), and runs on as far as the selectors read places
        // and siblings, to the children they read them on
        // (StyleUses::sibling_reach, places_forward, places_backward); a slot
        // shows some of a host's children, and every one's place may have
        // moved. Where the selectors read places only on
        // their subject, each child reached is computed again itself; where
        // they read them on an ancestor of the subject (`li:nth-child(odd)
        // span`, `h1 + div span`), with everything in it.
        constexpr std::size_t none = std::numeric_limits<std::size_t>::max();
        bool places_every = false;
        std::size_t first_start = none; // which element children a change starts at: the first and the last
        std::size_t last_start = 0;
        if (!all && resolver.set.counts_siblings && changed(holder->style_marks().children))
            all = true, all_why = RestyleWhy::ChildrenAll;
        if (!all && changed(holder->style_marks().children) && (uses.sibling_combinators || uses.positional)) {
            if (holder != &parent && !holder->is_shadow_root()) {
                if (uses.places_reach_any)
                    all = true, all_why = RestyleWhy::ChildrenAll;
                else
                    places_every = true;
            } else {
                std::size_t index = 0;
                for (dom::Node const* child : children) {
                    if (!child->is_element())
                        continue;
                    dom::Node::StyleMarks const& marks = child->style_marks();
                    if (changed(marks.siblings) || changed(marks.subtree) || !resolver.map.contains(static_cast<dom::Element const*>(child))) {
                        first_start = std::min(first_start, index);
                        last_start = index;
                    }
                    ++index;
                }
            }
        }
        std::size_t const sibling_reach = uses.sibling_reach;
        std::size_t passed_start = none; // the last element child a change starts at, walked past
        std::size_t element_index = 0;
        auto const read_forward = [&](dom::Element const& element) {
            return uses.places_forward_any || named_by(element, uses.places_forward);
        };
        // A new child (or one whose emptiness turned): the ones after it
        // through + and ~, themselves: as many as a run of + reaches, and
        // every one a run with a ~ can end on.
        std::size_t after_arrival_left = 0;
        bool passed_arrival = false;
        // Through `of S` a child whose own state changed moves the places of
        // the others among what S matches; with no other element among them
        // (the root, an only child) there is no place to move, and its change
        // is its own.
        auto const elements_among = [](std::vector<dom::Node*> const& nodes) {
            std::size_t count = 0;
            for (dom::Node const* node : nodes) {
                if (node->is_element() && ++count > 1)
                    break;
            }
            return count;
        };
        if (!all && uses.nth_of && elements_among(children) > 1) {
            for (dom::Node const* child : children) {
                if (child->is_element()
                    && (changed(child->style_marks().self)
                        || (uses.nth_of_reads_inside && forced.contains(static_cast<dom::Element const*>(child))))) {
                    all = true, all_why = RestyleWhy::NthOf;
                    break;
                }
            }
        }
        // What a slot shows are children of its host, siblings there of
        // every other child whichever slot each is drawn in, or none. One
        // of them whose own state changed may reach the ones after it in
        // the host through + and ~, and any of them through `of S`: those
        // are computed again whole. (Which features changed is known only
        // once the changed one is computed, and it may be drawn in another
        // slot or not at all, so this is not narrowed by them.)
        std::unordered_set<dom::Node const*> after_changed_sibling;
        if (!all && holder != &parent && !holder->is_shadow_root() && (uses.sibling_combinators || uses.nth_of)) {
            std::vector<dom::Node*> const& siblings = holder->children();
            for (std::size_t i = 0; i < siblings.size(); ++i) {
                if (!siblings[i]->is_element())
                    continue;
                dom::Node::StyleMarks const& marks = siblings[i]->style_marks();
                auto const* const sibling = static_cast<dom::Element const*>(siblings[i]);
                if (!changed(marks.self) && !changed(marks.subtree) && !forced.contains(sibling)
                    && !(uses.has_anchor_siblings && forced_subtrees.contains(sibling)))
                    continue;
                if (uses.nth_of) {
                    all = true, all_why = RestyleWhy::SlotSibling;
                } else {
                    for (std::size_t j = i + 1; j < siblings.size(); ++j)
                        after_changed_sibling.insert(siblings[j]);
                }
                break;
            }
        }
        // A sibling that changed reaches the ones after it through + and ~:
        // with everything in them (`after_change`), or, where only a changed
        // feature reaches them, themselves and what is inside the ones the
        // selectors reach into (`after_feature_change`).
        bool after_change = false;
        RestyleWhy after_change_why = RestyleWhy::AnchorSiblings; // for a trace
        bool after_feature_change = false;
        // Where a chain that a sibling's change starts is counted, for a
        // trace: under the parent that holds them.
        dom::Element const* const siblings_origin = parent.is_element() ? static_cast<dom::Element const*>(&parent) : nullptr;
        for (dom::Node const* child : children) {
            if (!bail.empty())
                return;
            if (!child->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*child);
            dom::Node::StyleMarks const& marks = element.style_marks();
            auto const kept = resolver.map.find(&element);
            std::size_t const at = element_index++;
            bool places_moved = places_every;
            if (first_start != none) {
                if (changed(marks.siblings) || changed(marks.subtree) || kept == resolver.map.end())
                    passed_start = at;
                places_moved = (passed_start != none && at - passed_start <= sibling_reach)
                    || (at >= first_start && read_forward(element))
                    || (at <= last_start && (uses.places_backward_any || named_by(element, uses.places_backward)));
            }
            bool const after_arrival = after_arrival_left > 0 || (passed_arrival && read_forward(element));
            if (after_arrival_left > 0)
                --after_arrival_left;
            // New: everything in it, and the siblings after it. A host whose
            // tree's sheets changed counts as new: its own :host rules are
            // among them.
            // Its children or their text changed where an :empty rule reads
            // them: itself, and the siblings after it, as a new child's are;
            // everything in it only where :empty is read above the subject.
            dom::ShadowRoot const* const hosted = element.shadow_root();
            bool const emptiness = (uses.empty || element.is_html("details")) && changed(marks.children);
            bool const arrived = kept == resolver.map.end() || changed(marks.subtree) || (emptiness && reads_emptiness_inside(element))
                || (hosted != nullptr && changed(hosted->style_marks().subtree));
            Redo redo = Redo::None;
            RestyleWhy why = RestyleWhy::Count;
            bool const beside_change = after_changed_sibling.contains(&element) || after_feature_change;
            if (all || after_change || arrived || turned_directions.contains(&element) || (forced_subtrees.contains(&element) && anchor_reach(element).any)
                || ((places_moved || after_arrival || beside_change) && reads_places_inside(element))) {
                redo = Redo::Subtree;
                why = from_parent == Redo::Subtree ? RestyleWhy::ParentSubtree
                    : kept == resolver.map.end() ? RestyleWhy::New
                    : changed(marks.subtree) ? RestyleWhy::MarkedSubtree
                    : all ? all_why
                    : after_change ? after_change_why
                    : hosted != nullptr && changed(hosted->style_marks().subtree) ? RestyleWhy::HostSheets
                    : arrived ? RestyleWhy::EmptinessInside
                    : forced_subtrees.contains(&element) && anchor_reach(element).any ? RestyleWhy::AnchorAll
                    : RestyleWhy::ReadsPlaces;
                static bool const traced_subtrees = [] { char const* const asked = std::getenv("SASHFOLD_TRACE_RESTYLE"); return asked && *asked && *asked != '0'; }();
                if (traced_subtrees && traced_count < 6) {
                    if (traced_count == 0)
                        std::cerr << "restyle uses: siblings " << uses.sibling_combinators << " above " << uses.siblings_above << " positional "
                                  << uses.positional << " above " << uses.positional_above << " nth-of " << uses.nth_of << "\n";
                    ++traced_count;
                    std::cerr << "restyle subtree: " << describe(element) << (all ? " all" : "") << (after_change ? " after-change" : "")
                              << (arrived ? (kept == resolver.map.end() ? " new" : changed(marks.subtree) ? " marked-subtree" : " marked-children") : "")
                              << (after_changed_sibling.contains(&element) ? " after-changed-sibling" : "")
                              << ((places_moved || after_arrival || beside_change) && !all && !arrived ? " reads-places" : "") << "\n";
                }
            }
            else if (changed(marks.self) || forced.contains(&element)) {
                redo = Redo::Own;
                why = changed(marks.self) ? RestyleWhy::OwnMark : RestyleWhy::Forced;
            } else if (changed(marks.animated) || from_parent == Redo::Self || (parent_recomputed && kept->second.inherits_explicitly)
                || reached(element, reaching) || places_moved || after_arrival || emptiness || beside_change) {
                redo = Redo::Self;
                if (restyle_traced()) {
                    why = changed(marks.animated) ? RestyleWhy::Animated
                        : from_parent == Redo::Self ? RestyleWhy::Inherited
                        : parent_recomputed && kept->second.inherits_explicitly ? RestyleWhy::InheritsExplicitly
                        : reached(element, reaching) ? RestyleWhy::Reached
                        : places_moved ? RestyleWhy::PlacesMoved
                        : after_arrival ? RestyleWhy::AfterArrival
                        : emptiness ? RestyleWhy::Emptiness
                        : RestyleWhy::BesideChange;
                }
            }
            if ((arrived || emptiness) && uses.sibling_combinators) {
                after_arrival_left = sibling_reach;
                passed_arrival = true;
            }
            // An anchor whose :has() may have turned reaches the elements
            // after it through the + or ~ that follow it in the selector.
            if (uses.has_anchor_siblings && forced_subtrees.contains(&element))
                after_change = true, after_change_why = RestyleWhy::AnchorSiblings;
            if (redo != Redo::None) {
                bool const by_siblings = why == RestyleWhy::ChildrenAll || why == RestyleWhy::NthOf || why == RestyleWhy::SlotSibling
                    || why == RestyleWhy::AnchorSiblings || why == RestyleWhy::ReadsPlaces
                    || why == RestyleWhy::PlacesMoved || why == RestyleWhy::AfterArrival || why == RestyleWhy::BesideChange
                    || why == RestyleWhy::ShadowSheets;
                bool const reaches_siblings = recompute(element, parent_style, redo, kept == resolver.map.end() ? nullptr : &kept_style(element),
                    reaching, why, by_siblings && siblings_origin ? siblings_origin : &element);
                if (reaches_siblings && uses.sibling_combinators)
                    after_feature_change = true;
                continue;
            }
            // Nothing in it changed, and nothing above reaches into it: its
            // styles stand as they are.
            if (!changed(marks.descendants) && !changed(marks.children) && reaching.empty())
                continue;
            std::vector<std::uint32_t> const offered = Resolver::identifier_hashes(element);
            for (std::uint32_t const hash : offered)
                resolver.ancestors.push(hash);
            update_children(element, kept_style(element), Redo::None, false, reaching);
            for (std::uint32_t const hash : offered)
                resolver.ancestors.pop(hash);
        }
    }

    // What a style may change without moving a box: what the painter reads
    // from the style as it draws, and the selector bookkeeping.
    static std::span<std::string_view const> painted_fields()
    {
        static constexpr std::string_view painted[] = {
            "opacity", "transforms", "filter", "backdrop_filter", "clip_path", "mask", "box_shadow", "outline",
            "background_color", "background_color_current", "background_repeats", "background_positions",
            "background_sizes", "background_origins", "background_clips", "background_blends", "background_attachments", "mix_blend",
            "accent_color", "caret_color", "caret_text_color",
            "text_fill_color", "text_stroke_color", "text_stroke_width", "border_image", "fill", "stroke", "fill_opacity",
            "stroke_opacity", "stroke_width", "fill_rule", "stroke_linecap", "stroke_linejoin", "stroke_miterlimit",
            "stroke_dasharray", "stroke_dashoffset", "stop_color", "stop_opacity", "clip_rule", "color_interpolation",
            "color_interpolation_filters", "shape_rendering", "text_rendering", "text_anchor", "paint_order", "marker_start",
            "marker_mid", "marker_end", "svg", "custom", "animation",
            "transition", "cursor", "selector_features", "scroll",
        };
        return painted;
    }

    // Whether a style computed again can move or resize a box, or make or
    // unmake one: anything beyond painted_fields. A transform is let through
    // only while the box has one before and after; whether the boxes as laid
    // out can take the new one is layout's to say (layout::restyle_in_place).
    // An effect that makes a stacking context or a containing block must
    // keep doing so.
    // `fields_differ` false: the caller has compared the two already and
    // found every field the same, so the fields are not gone through again.
    static bool moves_boxes(ComputedStyle const& before, ComputedStyle const& after, bool fields_differ = true)
    {
        if (fields_differ && first_style_difference_beyond(before, after, painted_fields()))
            return true;
        // A block container's ::first-line style comes of its own cascade
        // (an inline's is handed down afterwards, give_first_line_styles).
        if (is_block_container_display(after.display)
            && (static_cast<bool>(before.first_line) != static_cast<bool>(after.first_line)
                || (after.first_line && first_style_difference(*before.first_line, *after.first_line))))
            return true;
        return before.effects_stack() != after.effects_stack() || before.transformed() != after.transformed()
            || before.paints_through_effects() != after.paints_through_effects()
            || before.contains_absolute() != after.contains_absolute() || before.contains_fixed() != after.contains_fixed();
    }

    // What moves_boxes found, for a trace.
    static std::string_view moved_by(ComputedStyle const& before, ComputedStyle const& after)
    {
        if (std::optional<std::string_view> const field = first_style_difference_beyond(before, after, painted_fields()))
            return *field;
        return "a stacking context or containing block";
    }

    // Computes an element again and walks on into it; says whether the
    // change reaches the siblings after it.
    bool recompute(dom::Element const& element, ComputedStyle const& parent_style, Redo redo, ComputedStyle const* old,
        Reaching const& reaching, RestyleWhy why, dom::Element const* origin_element)
    {
        bool const is_root = element.parent() && element.parent()->type() == dom::NodeType::Document;
        if (is_root)
            resolver.root_font_size = resolver.initial_font_size;
        ComputedStyle style = resolver.compute_for(element, parent_style);
        ++computed;
        if (is_root) {
            if (old && old->font_size != style.font_size) {
                bail = "the root's font size changed, which every rem length reads";
                return false;
            }
            if (old && old->line_height != style.line_height) {
                bail = "the root's line height changed, which every rlh length reads";
                return false;
            }
            resolver.root_font_size = style.font_size;
            resolver.root_line = style.line_height;
            resolver.root_vertical = is_vertical(style.writing_mode);
        }
        GeneratedContent* const generated = resolver.dress(element, style);
        // Counters and quotation marks run through the document in tree
        // order; a change to what one element does with them reaches
        // everything after it: they are walked again once the update is
        // done (Resolver::recount).
        if (!old) {
            if (numbers_itself(style))
                counters_owed = true;
        } else {
            if (!same_counter_work(*old, style)
                || ((old->display == Display::None) != (style.display == Display::None) && subtree_numbers_itself(element))
                || (Resolver::scopes_counters(*old) != Resolver::scopes_counters(style) && subtree_numbers_itself(element)))
                counters_owed = true;
            style.list_item_value = old->list_item_value;
        }
        if (generated && generated->marker)
            resolver.resolve_generated(element, *generated->marker);
        if (generated && generated->before)
            resolver.resolve_generated(element, *generated->before);
        if (generated && generated->after)
            resolver.resolve_generated(element, *generated->after);

        // Custom properties settled again to the same values keep the object
        // they had, so that what inherits it sees the same one.
        if (old && old->custom && style.custom && old->custom != style.custom
            && same_custom_properties(*old->custom, *style.custom))
            style.custom = old->custom;
        Redo children = redo == Redo::Subtree ? Redo::Subtree : Redo::None;
        if (children == Redo::None && (!old || inherited_differ(*old, style)))
            children = Redo::Self;
        // An element's own change reaches, below it, the subjects of the
        // selectors that test the features it gained or lost, and the
        // siblings after it when one tests them on an earlier sibling. A
        // table's cells read its cellpadding and border as hints.
        bool reaches_siblings = false;
        Reaching below = reaching;
        std::string detail; // what the chain started here reaches by, for a trace
        if (redo == Redo::Own && children != Redo::Subtree) {
            if (!old || element.is_html("table")) {
                children = Redo::Subtree;
                reaches_siblings = true;
            } else {
                static std::vector<std::string> const none;
                std::vector<std::string> const& before = old->selector_features ? *old->selector_features : none;
                std::vector<std::string> const& after = style.selector_features ? *style.selector_features : none;
                std::vector<std::string> changed_features;
                std::set_symmetric_difference(before.begin(), before.end(), after.begin(), after.end(),
                    std::back_inserter(changed_features));
                for (std::string const& feature : changed_features) {
                    std::string const key = reach_key(feature);
                    auto const found = resolver.set.reach.find(key);
                    if (found == resolver.set.reach.end())
                        continue;
                    if (restyle_traced() && detail.size() < 120)
                        detail += (detail.empty() ? "" : " ") + key + (found->second.any ? "(any)" : "");
                    if (found->second.any)
                        children = Redo::Subtree;
                    below.push_back(&found->second);
                    reaches_siblings = reaches_siblings || resolver.set.reach_siblings.contains(key);
                }
            }
        }
        // An anchor with a change inside it: its :has() may have turned, which
        // reaches the subjects of the selectors it anchors.
        if (children != Redo::Subtree && forced_subtrees.contains(&element)) {
            AnchorReach const& anchored = anchor_reach(element);
            if (anchored.any)
                children = Redo::Subtree;
            else
                below.insert(below.end(), anchored.reaches.begin(), anchored.reaches.end());
            if (restyle_traced())
                detail += anchored.any ? (detail.empty() ? "anchor(any)" : " anchor(any)") : (detail.empty() ? "anchor" : " anchor");
        }
        if (&element == record.root) {
            record.root_cascaded = style;
            root_or_body_computed = true;
        }
        if (&element == record.body) {
            record.body_cascaded = style;
            root_or_body_computed = true;
        }
        // Compared once: most elements computed again come out as they were.
        bool const differs = old && first_style_difference(*old, style).has_value();
        bool const moves = old && moves_boxes(*old, style, differs);
        if (!old || moves || differs)
            styles_changed.push_back(&element);
        RestyleCensus::Origin mine;
        RestyleCensus::Origin const* const outer = census.current;
        if (restyle_traced()) {
            if (restyle_why_spreads(why) && outer) {
                census.count(*outer, why, old && !differs);
            } else {
                mine = { origin_element, why, std::move(detail) };
                census.count(mine, why, old && !differs);
                census.current = &mine;
            }
        }
        if (!old) {
            if (!layout) {
                moved = &element;
                moved_field = "a new style";
            }
            layout = true;
        } else if (!layout && moves) {
            layout = true;
            moved = &element;
            moved_field = moved_by(*old, style);
        } else if (!moves) {
            if (!layout && differs)
                repainted.push_back(&element);
            // Equal as they are (moves_boxes compares them), the
            // pseudo-elements' styles stay the objects the boxes laid out
            // from them point at — for an element computed again with no
            // change at all too, or those boxes would point at freed styles.
            style.generated = old->generated;
            style.first_letter = old->first_letter;
            style.first_line = old->first_line;
            style.placeholder = old->placeholder;
            style.control_track = old->control_track;
            style.control_fill = old->control_fill;
        }
        resolver.map.insert_or_assign(&element, std::move(style));
        ComputedStyle const& for_children = kept_style(element);
        std::vector<std::uint32_t> const offered = Resolver::identifier_hashes(element);
        for (std::uint32_t const hash : offered)
            resolver.ancestors.push(hash);
        update_children(element, for_children, children, true, below);
        for (std::uint32_t const hash : offered)
            resolver.ancestors.pop(hash);
        census.current = outer;
        return reaches_siblings;
    }
};

// Where an element stands, for a report: its tag, id and classes, and the
// child indexes that lead to it from the document.
std::string describe(dom::Element const& element)
{
    std::string text = "<" + element.local_name();
    if (dom::Attr const* id = element.find_attribute("id"))
        text += " id=\"" + id->value + "\"";
    if (dom::Attr const* classes = element.find_attribute("class"))
        text += " class=\"" + classes->value + "\"";
    text += "> at ";
    std::vector<std::uint32_t> path;
    for (dom::Node const* node = &element; node->parent(); node = node->parent())
        path.push_back(node->index());
    for (std::size_t i = path.size(); i-- > 0;)
        text += "/" + std::to_string(path[i]);
    return text;
}

}

double has_turned_ms() { return g_has_turned_ms; }

RestyleCheckCounts restyle_check_counts() { return { g_restyle_checks, g_restyle_check_differences }; }

StyleSharingCounts style_sharing_counts()
{
    StyleSharingCounts counts { g_styles_shared, g_styles_kept_to_share, g_styles_shared_wrongly, {} };
    for (std::size_t i = static_cast<std::size_t>(Unshared::Root); i < static_cast<std::size_t>(Unshared::Count); ++i) {
        if (std::uint64_t const count = g_styles_unshared[i])
            counts.unshared.emplace_back(unshared_names[i], count);
    }
    return counts;
}
void set_style_sharing(int mode) { g_style_sharing = mode; }

// The whole resolution, and the incremental one over it; a friend of
// StyleSet, which keeps its compiled rules to itself.
struct Restyler {
    // Readies a resolver to cascade one element, or its pseudo-elements,
    // alone, from the styles of the page.
    static void prepare_for_one(Resolver& resolver, dom::Element const& element, StyleMap const& styles)
    {
        // What the cascade reads besides the rules: the root's font size (rem),
        // and the styles of the element and the elements it is in — the query
        // containers a rule's @container asks, the box cq units measure. The
        // ancestor filter is given the identifiers of every element above, in
        // the flat tree and the node tree both: one it holds that a selector
        // does not need costs only a test, one it lacks would lose a rule.
        std::vector<dom::Element const*> chain;
        for (dom::Node const* node = &element; node; node = dom::flat_parent(*node)) {
            if (node->is_element())
                chain.push_back(static_cast<dom::Element const*>(node));
        }
        for (dom::Element const* above : chain) {
            if (auto const it = styles.find(above); it != styles.end())
                resolver.map.emplace(above, it->second);
            if (above != &element) {
                for (std::uint32_t const hash : Resolver::identifier_hashes(*above))
                    resolver.ancestors.push(hash);
            }
        }
        for (dom::Node const* node = element.parent(); node; node = node->parent()) {
            if (node->is_element() && std::find(chain.begin(), chain.end(), node) == chain.end()) {
                for (std::uint32_t const hash : Resolver::identifier_hashes(static_cast<dom::Element const&>(*node)))
                    resolver.ancestors.push(hash);
            }
        }
        if (!chain.empty()) {
            if (auto const root = styles.find(chain.back()); root != styles.end())
                resolver.root_font_size = root->second.font_size, resolver.root_line = root->second.line_height,
                resolver.root_vertical = is_vertical(root->second.writing_mode);
        }
    }

    static StyleMap resolve_whole(dom::Document const& document, StyleSet const& set, StyleRecord* record, StyleMap const* previous = nullptr)
    {
        set.m_rules->viewport_lengths = 0; // said again by this resolution
        bool const read_containers = std::exchange(set.m_rules->reads_containers, false);
        set.m_rules->shared.forget(); // and every style cascaded again
        Resolver resolver(*set.m_rules);
        resolver.previous_styles = previous;
        // (Kept as it goes: the whole resolution says anew whether any
        // container is asked, and it is too late for the first by then.)
        if (record && previous) {
            resolver.record_before = true;
            if (read_containers && set.m_rules->settling == RuleSet::Settling::No) {
                for (auto const& [element, style] : *previous)
                    set.m_rules->before_exchange.try_emplace(element, std::make_shared<ComputedStyle const>(style));
            }
        }
        if (record) {
            record->first_style_owners.clear();
            resolver.first_style_owners = &record->first_style_owners;
        }
        ComputedStyle initial;
        resolver.begin_with_preferences(initial);
        resolver.resolve_tree(document, initial);
        if (record) {
            record->first_styles_live = !record->first_style_owners.empty();
            record->handed_first_letters.clear();
            resolver.hand_down_first_letters(document, &record->handed_first_letters);
        } else {
            resolver.hand_down_first_letters(document);
        }
        if (set.m_rules->uses.first_letter)
            resolver.give_first_line_styles(document, nullptr);
        RootAndBody const pair = root_and_body(document);
        if (record) {
            record->has_answers.clear();
            record->document = &document;
            record->set_generation = set.m_rules->generation;
            record->quirks = static_cast<int>(document.quirks_mode);
            record->root = pair.root;
            record->body = pair.body;
            record->root_cascaded.reset();
            record->body_cascaded.reset();
            if (auto const it = pair.root ? resolver.map.find(pair.root) : resolver.map.end(); it != resolver.map.end())
                record->root_cascaded = it->second;
            if (auto const it = pair.body ? resolver.map.find(pair.body) : resolver.map.end(); it != resolver.map.end())
                record->body_cascaded = it->second;
        }
        settle_root_and_body(resolver.map, pair);
        return std::move(resolver.map);
    }

    static RestyleOutcome update(dom::Document const& document, StyleSet const& set, StyleMap& styles, StyleRecord& record)
    {
        RuleSet const& rules = *set.m_rules;
        if (rules.settling == RuleSet::Settling::No && rules.transitions_waiting.empty()) {
            rules.before_exchange.clear();
            rules.anchor_results_before = rules.anchor_results;
        }
        std::string_view reason;
        if (record.read_at == 0 || record.document != &document)
            reason = "nothing computed before";
        else if (record.set_generation != rules.generation)
            reason = "the rules or the viewport changed";
        else if (record.quirks != static_cast<int>(document.quirks_mode))
            reason = "the quirks mode changed";
        else if (document.style_everything_at() >= record.read_at)
            reason = "the document asked for everything";
        else if (document.style_removals_from() > record.read_at)
            reason = "too many removals to follow";
        else if (rules.uses.has_beyond_ancestors)
            reason = "a :has() reaches past the ancestors of a change";
        else if (!(root_and_body(document) == RootAndBody { record.root, record.body }))
            reason = "the root or body is another element";
        std::uint32_t const since = record.read_at;
        record.read_at = document.advance_style_clock();
        if (reason.empty()) {
            Resolver resolver(rules);
            resolver.map = std::move(styles);
            resolver.previous_styles = &resolver.map;
            resolver.record_before = true;
            resolver.first_style_owners = &record.first_style_owners;
            Updater updater { resolver, rules.uses, record, since, {}, {}, {}, 0, {}, false, false, {}, {}, false, nullptr, {}, 0, {}, {}, false };
            updater.run(document);
            if (restyle_traced() && updater.bail.empty())
            {
                RuleSet::HasReads const& reads = rules.has_reads;
                std::string const flags = rules.uses.has ? " (arguments read " + std::to_string(reads.keys.size()) + " features" + (reads.types ? ", types" : "")
                        + (reads.unkeyed ? ", any element" : "") + (reads.places ? ", places" : "") + (reads.text ? ", emptiness" : "")
                        + (reads.other ? ", more" : "") + ")"
                                                         : std::string();
                updater.census.print(updater.computed, updater.forced.size(), updater.forced_subtrees.size(), flags);
            }
            if (updater.bail.empty() && updater.counters_owed) {
                resolver.recount(document);
                updater.layout = true;
            }
            if (updater.bail.empty()) {
                if (rules.uses.first_letter) {
                    // (An owner that left the tree, or lost its style to
                    // an update that did not compute it, is one no longer.)
                    std::erase_if(record.first_style_owners, [&resolver](dom::Element const* owner) {
                        auto const found = resolver.map.find(owner);
                        return found == resolver.map.end() || !(found->second.first_letter || found->second.first_line);
                    });
                    bool const owners = !record.first_style_owners.empty();
                    if (owners || record.first_styles_live || !record.handed_first_letters.empty()) {
                        resolver.hand_down_first_letters_again(document, record.handed_first_letters);
                        resolver.give_first_line_styles(document, nullptr);
                    }
                    record.first_styles_live = owners;
                }
                styles = std::move(resolver.map);
                RestyleOutcome outcome { updater.computed, false, {}, true, {}, {}, false, {} };
                // The handed-down ::first-letter styles are their owners'
                // objects, kept by a change that only paints; a ::first-line
                // style made anew is another object than the boxes hold.
                outcome.layout = updater.layout || resolver.first_lines_replaced > 0;
                outcome.repainted = std::move(updater.repainted);
                outcome.changed = std::move(updater.styles_changed);
                outcome.boxes_reset = updater.counters_owed || resolver.first_lines_replaced > 0;
                if (updater.moved)
                    outcome.moved = describe(*updater.moved) + ": " + std::string(updater.moved_field);
                else if (updater.layout)
                    outcome.moved = "an element left the tree";
                else if (resolver.first_lines_replaced > 0)
                    outcome.moved = "a ::first-line style changed";
                if (g_check_restyle)
                    check_live(document, set, styles);
                return outcome;
            }
            styles = std::move(resolver.map);
            reason = updater.bail;
        }
        StyleMap const before = std::move(styles);
        styles = resolve_whole(document, set, &record, &before);
        return RestyleOutcome { styles.size(), true, reason, true, {}, {}, true, {} };
    }

    // Compares an incremental update's styles with a whole resolution of
    // the document, as it stands, and tells each element that differs on
    // stderr (the first few of an update) and in the counts. The whole
    // resolution is given the kept styles as the ones from before, as a
    // whole restyle is, so that it starts no transition and cancels none.
    static void check_live(dom::Document const& document, StyleSet const& set, StyleMap const& styles)
    {
        unsigned const kept_bits = set.m_rules->viewport_lengths;
        bool const kept_containers = set.m_rules->reads_containers;
        StyleMap const fresh = resolve_whole(document, set, nullptr, &styles);
        set.m_rules->viewport_lengths = kept_bits;
        set.m_rules->reads_containers = kept_containers;
        ++g_restyle_checks;
        std::size_t differences = 0;
        std::vector<dom::Node const*> pending { &document };
        while (!pending.empty()) {
            dom::Node const* node = pending.back();
            pending.pop_back();
            if (node->is_element()) {
                auto const& element = static_cast<dom::Element const&>(*node);
                auto const expected = fresh.find(&element);
                auto const actual = styles.find(&element);
                std::string found;
                if (expected == fresh.end())
                    found = "not resolved from scratch";
                else if (actual == styles.end())
                    found = "no style kept";
                else if (std::optional<std::string_view> const field = first_style_difference(expected->second, actual->second))
                    found = std::string(*field);
                if (!found.empty() && ++differences <= 5)
                    std::cerr << "restyle check: " + describe(element) + ": " + found + "\n";
            }
            std::vector<dom::Node*> const& children = dom::flat_children(*node);
            for (std::size_t i = children.size(); i-- > 0;)
                pending.push_back(children[i]);
        }
        if (styles.size() != fresh.size()) {
            ++differences;
            std::cerr << "restyle check: " + std::to_string(styles.size()) + " styles kept for " + std::to_string(fresh.size()) + " elements in the tree\n";
        }
        if (differences > 5)
            std::cerr << "restyle check: " + std::to_string(differences) + " differences in all\n";
        g_restyle_check_differences += differences;
    }

    static std::optional<std::string> check(dom::Document const& document, StyleSet const& set, StyleMap const& styles)
    {
        unsigned const kept_bits = set.m_rules->viewport_lengths;
        StyleMap const fresh = resolve_whole(document, set, nullptr);
        set.m_rules->viewport_lengths = kept_bits;
        std::optional<std::string> found;
        std::vector<dom::Node const*> pending { &document };
        while (!pending.empty() && !found) {
            dom::Node const* node = pending.back();
            pending.pop_back();
            if (node->is_element()) {
                auto const& element = static_cast<dom::Element const&>(*node);
                auto const expected = fresh.find(&element);
                auto const actual = styles.find(&element);
                if (expected == fresh.end())
                    found = describe(element) + ": not resolved from scratch";
                else if (actual == styles.end())
                    found = describe(element) + ": no style kept";
                else if (std::optional<std::string_view> const field = first_style_difference(expected->second, actual->second))
                    found = describe(element) + ": " + std::string(*field);
            }
            std::vector<dom::Node*> const& children = dom::flat_children(*node);
            for (std::size_t i = children.size(); i-- > 0;)
                pending.push_back(children[i]);
        }
        if (!found && styles.size() != fresh.size())
            found = std::to_string(styles.size()) + " styles kept for " + std::to_string(fresh.size()) + " elements in the tree";
        return found;
    }
};

RestyleOutcome update_styles(dom::Document const& document, StyleSet const& set, StyleMap& styles, StyleRecord& record)
{
    StylesBeingComputed const computing;
    document.pointer_states_read = set.uses().pointer_states;
    return Restyler::update(document, set, styles, record);
}

std::optional<std::string> check_incremental(dom::Document const& document, StyleSet const& set, StyleMap const& styles)
{
    return Restyler::check(document, set, styles);
}

void set_gap_sink(GapSink sink)
{
    gap_sink() = std::move(sink);
}

std::vector<std::string> physical_property_names(std::string_view name, ComputedStyle const& style)
{
    if (std::optional<LogicalMap> const logical = logical_mapping(name, style.direction == Direction::Rtl, style.writing_mode))
        return logical->names;
    return { std::string(name) };
}

std::optional<double> parse_number_value(ComponentValue const& value)
{
    if (value.is_token(Token::Type::Number))
        return value.token().numeric_value;
    if (!value.is_function())
        return std::nullopt;
    std::string const name = lowercase_name(value.function().name);
    if (!is_math_function(name))
        return std::nullopt;
    LengthContext const context {};
    CalcEvaluator evaluator({ &value }, context, false);
    std::optional<CalcValue> const result = evaluator.whole();
    if (!result || !result->number)
        return std::nullopt;
    // A calculation that comes to NaN at the top level is zero
    // (css-values-4 §10.9).
    return std::isnan(result->scalar) ? 0.0 : static_cast<double>(result->scalar);
}

std::optional<double> parse_percentage_value(ComponentValue const& value)
{
    if (value.is_token(Token::Type::Percentage))
        return value.token().numeric_value;
    if (!value.is_function())
        return std::nullopt;
    std::string const name = lowercase_name(value.function().name);
    if (!is_math_function(name))
        return std::nullopt;
    LengthContext const context {};
    CalcEvaluator evaluator({ &value }, context, true);
    std::optional<CalcValue> const result = evaluator.whole();
    if (!result || result->number || result->px != 0)
        return std::nullopt;
    return std::isnan(result->percent) ? 0.0 : static_cast<double>(result->percent);
}

std::optional<Color> parse_color_text(std::string_view text, Color current)
{
    // One component value and the white space around it; currentcolor has
    // nothing to be current against here, so it is no color.
    ComponentValue const* only = nullptr;
    std::vector<ComponentValue> const values = parse_component_value_list(text);
    for (ComponentValue const& value : values) {
        if (value.is_token(Token::Type::Whitespace))
            continue;
        if (only)
            return std::nullopt;
        only = &value;
    }
    if (!only || (only->is_token(Token::Type::Ident) && ascii_ci_equals(only->token().value, "currentcolor")))
        return std::nullopt;
    return parse_color_component(*only, current);
}

std::optional<ColorF> parse_color_text_wide(std::string_view text, Color current)
{
    ComponentValue const* only = nullptr;
    std::vector<ComponentValue> const values = parse_component_value_list(text);
    for (ComponentValue const& value : values) {
        if (value.is_token(Token::Type::Whitespace))
            continue;
        if (only)
            return std::nullopt;
        only = &value;
    }
    if (!only || (only->is_token(Token::Type::Ident) && ascii_ci_equals(only->token().value, "currentcolor")))
        return std::nullopt;
    return parse_color_component_wide(*only, current);
}

bool is_system_color_name(std::string_view name)
{
    std::vector<ComponentValue> const values = parse_component_value_list(name);
    if (values.size() != 1 || !values.front().is_token(Token::Type::Ident) || ascii_ci_equals(name, "transparent") || ascii_ci_equals(name, "currentcolor"))
        return false;
    for (NamedColor const& entry : named_colors) {
        if (ascii_ci_equals(name, entry.name))
            return false;
    }
    return parse_color_component(values.front(), Color {}).has_value();
}

bool is_non_legacy_color_text(std::string_view text)
{
    std::vector<ComponentValue> const values = parse_component_value_list(text);
    return std::ranges::any_of(values, [](ComponentValue const& value) { return is_non_legacy_color(value); });
}


std::optional<FilterList> parse_filter_text(std::string_view text, float font_size, Color current)
{
    std::vector<ComponentValue> const values = parse_component_value_list(text);
    std::vector<ComponentValue const*> const parts = significant(values);
    if (parts.empty() || Resolver::wide_keyword(parts) || Resolver::contains_var(values))
        return std::nullopt;
    RuleSet const scratch;
    Resolver resolver(scratch);
    ComputedStyle style;
    style.font_size = font_size;
    style.color = current;
    // Something the declaration has to replace: one that is dropped leaves
    // it where it was.
    auto const unset = std::make_shared<FilterList const>();
    style.filter = unset;
    Declaration filter;
    filter.name = "filter";
    filter.value = values;
    bool a = false, b = false, c = false, d = false;
    resolver.apply(style, filter, nullptr, a, b, c, d);
    if (style.filter == unset)
        return std::nullopt;
    return style.filter ? *style.filter : FilterList {};
}

std::optional<FontShorthandValue> parse_font_shorthand_text(std::string_view text, float parent_font_size, ComputedStyle const* around)
{
    std::vector<ComponentValue> const values = parse_component_value_list(text);
    std::vector<ComponentValue const*> const parts_list = significant(values);
    if (parts_list.empty() || Resolver::wide_keyword(parts_list) || Resolver::contains_var(values))
        return std::nullopt;
    std::optional<FontShorthand> const parts = split_font_shorthand(parts_list);
    if (!parts)
        return std::nullopt;
    RuleSet const scratch;
    Resolver resolver(scratch);
    ComputedStyle parent;
    if (around)
        parent = inherited_style(*around);
    parent.font_size = parent_font_size;
    if (around) {
        // `lh` in the size is a line of the element around.
        resolver.styled_line = resolver.outer_line = around->line_height;
        resolver.styled_line_font_size = resolver.outer_line_font_size = around->font_size;
    }
    ComputedStyle style = inherited_style(parent);
    // The size first, as the cascade takes it; a size it refuses leaves the
    // sentinel, and the whole value is refused.
    style.font_size = -1;
    Declaration size_only;
    size_only.name = "font-size";
    size_only.value.push_back(*parts->size);
    resolver.apply_font_size(style, parent, size_only);
    if (!(style.font_size >= 0))
        return std::nullopt;
    style.font_family = nullptr;
    Declaration font;
    font.name = "font";
    font.value = values;
    bool a = false, b = false, c = false, d = false;
    resolver.apply(style, font, nullptr, a, b, c, d);
    if (!style.font_family)
        return std::nullopt;
    FontShorthandValue out;
    out.size = style.font_size;
    out.weight = style.font_weight;
    out.italic = style.font_style != FontStyle::Normal;
    out.oblique = style.font_style == FontStyle::Oblique;
    out.stretch = style.font_stretch;
    out.families = *style.font_family;
    for (ComponentValue const* value : parts->before) {
        if (is_ident(value, "small-caps"))
            out.small_caps = true;
    }
    return out;
}

// --- @supports (css-conditional-3 §6) and CSS.supports() (§8) --------------

namespace {

// A ComputedStyle nudged off every default value it easily can be, by
// running a pile of ordinary declarations through the real cascade: a
// second baseline for declaration_is_supported's diff below, so a tested
// value that happens to equal ONE baseline's existing field is never
// mistaken for one the resolver silently dropped.
ComputedStyle const& perturbed_style_baseline()
{
    static ComputedStyle const baseline = [] {
        RuleSet const scratch;
        Resolver resolver(scratch);
        ComputedStyle style;
        bool a = false, b = false, c = false, d = false;
        for (Declaration const& declaration : parse_declaration_list(
                 "color: rgb(12, 34, 56); background-color: rgb(65, 43, 21); "
                 "display: flex; position: absolute; float: right; clear: both; "
                 "top: 13px; left: 17px; right: 19px; bottom: 23px; "
                 "width: 123px; height: 456px; "
                 "margin: 11px 12px 13px 14px; padding: 21px 22px 23px 24px; "
                 "border-width: 3px; border-style: dashed; text-align: right; "
                 "font-size: 37px; line-height: 2.5; opacity: 0.42; visibility: hidden; "
                 "overflow: scroll; z-index: 99; letter-spacing: 3px; word-spacing: 4px; "
                 "text-indent: 5px; white-space: pre; direction: rtl; "
                 "vertical-align: last middle top; dominant-baseline: hanging; text-box: trim-start cap; line-fit-edge: ex; "
                 "initial-letter: 7 5; "
                 "list-style-type: square; content: 'x'; "
                 "font-weight: 700; font-style: italic; font-stretch: 150%; font-kerning: none; "
                 "font-synthesis: none; text-transform: uppercase; text-decoration: underline; "
                 "box-sizing: border-box; pointer-events: none; word-break: break-all; "
                 "overflow-wrap: anywhere; flex-direction: column; justify-content: center; "
                 "align-items: center; appearance: auto; "
                 // Every keyword property off its initial value too, so that
                 // a value naming the initial one (object-fit: fill) is seen
                 // to be taken.
                 "container-name: perturbed; container-type: size; contain-intrinsic-size: 7px 9px; content-visibility: auto; "
                 "object-fit: cover; object-position: 10% 20%; object-view-box: inset(1px); image-rendering: pixelated; image-orientation: none; image-resolution: 7dppx snap; hyphens: auto; "
                 "scroll-timeline-axis: inline; view-timeline-axis: inline; view-timeline-inset: 1px; timeline-scope: --perturbed; text-align-last: center; "
                 "text-justify: inter-word; table-layout: fixed; border-collapse: collapse; caption-side: bottom; "
                 "empty-cells: hide; list-style-position: inside; flex-wrap: wrap; align-self: center; "
                 "align-content: center; justify-items: center; justify-self: center; order: 3; flex-grow: 2; "
                 "flex-shrink: 3; flex-basis: 10px; row-gap: 3px; column-gap: 4px; min-width: 5px; "
                 "min-height: 6px; max-width: 7px; max-height: 8px; outline: 2px dotted rgb(1, 2, 3); "
                 "outline-offset: 2px; border-radius: 3px; text-orientation: upright; unicode-bidi: isolate; "
                 "box-shadow: 1px 2px; text-shadow: 3px 4px; "
                 "line-break: strict; fill: rgb(4, 5, 6); stroke: rgb(7, 8, 9); stroke-width: 3px; "
                 "fill-opacity: 0.5; stroke-opacity: 0.5; stroke-linecap: round; stroke-linejoin: round; "
                 "stroke-miterlimit: 7; stroke-dasharray: 1 2; stroke-dashoffset: 3; fill-rule: evenodd; "
                 "stop-color: rgb(10, 11, 12); stop-opacity: 0.5; border-spacing: 2px; translate: 1px; "
                 "clip-rule: evenodd; color-interpolation: linearrgb; color-interpolation-filters: srgb; shape-rendering: crispedges; "
                 "text-rendering: optimizespeed; text-anchor: end; paint-order: markers stroke; marker: url(#perturbed); "
                 "cx: 7px; cy: 7px; r: 7px; rx: 7px; ry: 7px; x: 7px; y: 7px; d: path('M 7 7'); flood-color: rgb(1, 2, 3); "
                 "flood-opacity: 0.5; lighting-color: rgb(1, 2, 3); vector-effect: non-scaling-stroke; "
                 "aspect-ratio: 2; grid-auto-flow: column; border-color: rgb(13, 14, 15); "
                 "font-variant: no-common-ligatures small-caps historical-forms oldstyle-nums jis78 super; "
                 "font-feature-settings: \"zero\" 3; font-variation-settings: \"wght\" 3; font-language-override: \"TRK\"; font-family: monospace; quotes: none; counter-reset: x; "
                 "counter-increment: x; background-repeat: no-repeat; background-clip: content-box; "
                 "background-origin: content-box; background-size: cover; background-position: 1px 2px; "
                 "background-image: linear-gradient(red, blue); background-attachment: local; "
                 "animation-timeline: scroll(); backdrop-filter: blur(1px); clip: rect(1px, 2px, 3px, 4px); "
                 "clip-path: circle(5px); contain: paint; cursor: pointer; filter: blur(1px); "
                 "grid-auto-columns: 10px; grid-auto-rows: 11px; grid-row-start: 2; grid-row-end: 3; "
                 "grid-column-start: 4; grid-column-end: 5; grid-template-columns: 12px; grid-template-rows: 13px; "
                 "grid-template-areas: \"a\"; hyphenate-character: \"=\"; interactivity: inert; isolation: isolate; "
                 "list-style-image: url(perturbed.png); perspective: 14px; text-decoration-skip-ink: none; "
                 "text-decoration-color: rgb(1, 2, 3); text-decoration-skip-spaces: all; text-decoration-inset: 3px; "
                 "text-emphasis: open triangle rgb(4, 5, 6); text-emphasis-position: under left; "
                 "ruby-align: start; ruby-merge: merge; ruby-overhang: spaces; ruby-position: under; "
                 "text-decoration-style: wavy; text-decoration-thickness: 2px; text-overflow: ellipsis; "
                 "text-underline-offset: 3px; text-underline-position: under; user-select: none; "
                 "will-change: transform; content-visibility: hidden; contain-intrinsic-size: 15px 16px; "
                 "mix-blend-mode: multiply; background-blend-mode: multiply; -webkit-text-fill-color: rgb(1, 2, 3); accent-color: rgb(4, 5, 6); caret-color: rgb(7, 8, 9) rgb(10, 11, 12); "
                 "-webkit-text-stroke: 3px rgb(1, 2, 3); text-wrap-style: stable; "
                 "border-image: linear-gradient(red, blue) 7 / 8px / 9px space; column-count: 2; column-width: 7px; column-rule: 2px solid rgb(1, 2, 3); "
                 "column-span: all; column-fill: auto; break-before: column; break-after: column; "
                 "break-inside: avoid; orphans: 3; widows: 3; color-scheme: dark; box-decoration-break: clone; writing-mode: vertical-rl; "
                 "-webkit-box-orient: vertical; line-clamp: 3; grid-lanes-direction: row track-reverse; "
                 "grid-lanes-pack: dense; flow-tolerance: 3px; "
                 "text-overflow: \"x\" fade; block-ellipsis: \"x\"; max-lines: 9; continue: discard; overflow-clip-margin: border-box 3px; "
                 "scroll-marker-group: after tabs; scroll-target-group: auto; scroll-axis-lock: none; scrollbar-gutter: stable; "
                 "scroll-margin: 1px 2px 3px 4px; scroll-padding: 1px 2px 3px 4px; scroll-snap-type: x mandatory; "
                 "shape-outside: circle(3px); shape-margin: 7px; shape-image-threshold: 0.3; "
                 "anchor-name: --perturbed; anchor-scope: all; position-anchor: --perturbed; position-area: top left; "
                 "position-try-fallbacks: flip-block; position-try-order: most-width; position-visibility: no-overflow; "
                 "scroll-snap-align: start end; scroll-snap-stop: always; scroll-behavior: smooth; overscroll-behavior: contain none;"))
            resolver.apply(style, declaration, nullptr, a, b, c, d);
        return style;
    }();
    return baseline;
}

// Whether applying `declaration` to a private copy of `style` (it is taken
// by value: only this call's own copy is ever touched) leaves any byte of
// it different from what it started as — the only sign apply() gives that
// it recognized the declaration and accepted its value, since a rejected
// one is always a silent no-op. Snapshotted from the very same object in
// place, before and after, so a copy constructor's own choice of padding
// bytes is never mistaken for a change.
bool applying_changes_style(Resolver& resolver, ComputedStyle style, Declaration const& declaration)
{
    std::vector<std::byte> before(sizeof(ComputedStyle));
    std::memcpy(before.data(), &style, sizeof(ComputedStyle));
    bool a = false, b = false, c = false, d = false;
    resolver.apply(style, declaration, nullptr, a, b, c, d);
    return std::memcmp(before.data(), &style, sizeof(ComputedStyle)) != 0;
}

// var( <custom-property-name> , <declaration-value>? ): a custom property's
// name first, then nothing or a comma and the fallback — at every depth,
// fallbacks included.
bool var_references_are_well_formed(std::vector<ComponentValue> const& values)
{
    for (ComponentValue const& value : values) {
        if (value.is_block() && !var_references_are_well_formed(value.block().values))
            return false;
        if (!value.is_function())
            continue;
        std::vector<ComponentValue> const& arguments = value.function().values;
        if (Resolver::is_var(value)) {
            std::vector<ComponentValue const*> const parts = significant(arguments);
            if (parts.empty() || !parts[0]->is_token(Token::Type::Ident)
                || !parts[0]->token().value.starts_with("--") || parts[0]->token().value.size() < 3)
                return false;
            if (parts.size() > 1 && !parts[1]->is_token(Token::Type::Comma))
                return false;
        }
        if (!var_references_are_well_formed(arguments))
            return false;
    }
    return true;
}

// at-rule( <at-keyword-token> ) (css-conditional-5 §5.1): whether the
// engine does anything with rules of that name.
bool at_rule_is_supported(std::vector<ComponentValue> const& arguments)
{
    std::vector<ComponentValue const*> const parts = significant(arguments);
    if (parts.size() != 1 || !parts[0]->is_token(Token::Type::AtKeyword))
        return false;
    std::string_view const name = parts[0]->token().value;
    return ascii_ci_equals(name, "media") || ascii_ci_equals(name, "supports") || ascii_ci_equals(name, "import")
        || ascii_ci_equals(name, "font-face");
}

} // namespace

// For the census: a declaration of a property that is read, whose value is
// not — by what the value is made of, its numbers and names of its own left
// out so that alike ones count together. One that waits for a var() cannot
// be judged here.
void note_refused_value(Declaration const& declaration)
{
    std::string const name = lowercase_copy(declaration.name);
    if (name.starts_with("--") || name.starts_with("-moz-") || name.starts_with("-ms-") || name.starts_with("-o-"))
        return;
    auto const waits = [](auto const& self, std::vector<ComponentValue> const& values) -> bool {
        return std::any_of(values.begin(), values.end(), [&](ComponentValue const& value) {
            if (value.is_function())
                return ascii_ci_equals(value.function().name, "var") || ascii_ci_equals(value.function().name, "env") || self(self, value.function().values);
            return value.is_block() && self(self, value.block().values);
        });
    };
    if (declaration.value.empty() || waits(waits, declaration.value) || declaration_is_supported(name, declaration.value))
        return;
    // Not a property at all: counted by its name already.
    bool unknown = false;
    {
        ComponentValue inherit;
        Token word;
        word.type = Token::Type::Ident;
        word.value = "inherit";
        inherit.value = std::move(word);
        unknown = !declaration_is_supported(name, { inherit });
    }
    if (unknown)
        return;
    std::string text = name + ": ";
    append_selector_text(declaration.value, text);
    note_gap("css value", text);
}

// A declaration is supported when the resolver actually understands
// `property` and accepts `value` for it — decided by literally trying the
// resolver's own cascade logic on a scratch style, so this can never drift
// from what apply() and compile_rules actually do, the way a hand-kept
// list of properties and value shapes would.
bool copy_longhand(std::string_view name, ComputedStyle& to, ComputedStyle const& from)
{
    for (Resolver::PropertyCopy const& property : Resolver::property_copies()) {
        if (property.name == name) {
            property.copy(to, from);
            return true;
        }
    }
    return false;
}

std::vector<std::string_view> const& copied_longhands()
{
    static std::vector<std::string_view> const names = [] {
        std::vector<std::string_view> list;
        for (Resolver::PropertyCopy const& property : Resolver::property_copies()) {
            if (!shorthand_longhands(property.name) && !property_alias_of(property.name))
                list.push_back(property.name);
        }
        return list;
    }();
    return names;
}

void apply_declaration_alone(ComputedStyle& style, Declaration const& declaration)
{
    RuleSet const scratch;
    Resolver resolver(scratch);
    bool a = false, b = false, c = false, d = false;
    resolver.apply(style, declaration, nullptr, a, b, c, d);
}

bool svg_presentation_attribute(dom::Element const& element, std::string_view name)
{
    return is_svg_presentation_attribute(element, name);
}

bool declaration_is_supported(std::string_view property, std::vector<ComponentValue> const& value)
{
    // Custom properties take any token soup: there is no value grammar to
    // fail (css-conditional-3 §6). "--" alone names none (css-variables-1's
    // <custom-property-name> needs something after the two dashes), so it
    // falls through to the ordinary check below, where no property named
    // just "--" is known either.
    if (property.starts_with("--") && property.size() > 2)
        return true;
    if (property.empty() || value.empty())
        return false;
    // `all` takes the CSS-wide keywords alone (css-cascade-4 §3.2), and the
    // cascade expands it before apply() would see it.
    if (ascii_ci_equals(property, "all"))
        return Resolver::wide_keyword(significant(value)).has_value();

    Declaration declaration;
    declaration.name = std::string(property);
    declaration.value = value;

    RuleSet const scratch;
    Resolver resolver(scratch);

    // Whether the cascade's dispatch recognizes the name at all: probe the
    // same signal apply() gives an unknown property with — see
    // t_unknown_property_probe — so this never drifts from what a real
    // declaration would do.
    bool unknown = false;
    t_unknown_property_probe = &unknown;
    bool const changed_default = applying_changes_style(resolver, ComputedStyle {}, declaration);
    t_unknown_property_probe = nullptr;
    if (unknown)
        return false;
    // A value holding var() is valid at parse time whatever else it holds
    // (css-variables-1 §3): it is judged only once substituted, at
    // computed-value time. Each var() must still be well formed.
    if (Resolver::contains_var(value))
        return var_references_are_well_formed(value);
    if (changed_default)
        return true;
    // Every real property accepts the CSS-wide keywords, whatever the
    // property's own branch just made of the literal word as a color or a
    // length — apply() only expands these earlier, in the cascade proper
    // (see wide_keyword's callers), not inside the per-property dispatch
    // this probes directly.
    if (Resolver::wide_keyword(significant(value)))
        return true;
    // color: currentcolor is inherit, which the cascade settles the same way.
    if (std::vector<ComponentValue const*> const words = significant(value); ascii_ci_equals(property, "color") && words.size() == 1
        && words[0]->is_token(Token::Type::Ident) && ascii_ci_equals(words[0]->token().value, "currentcolor"))
        return true;
    // font-size is taken in the cascade's first pass, which apply() leaves
    // it to: asked there, with a sentinel only a valid size replaces.
    if (ascii_ci_equals(property, "font-size")) {
        ComputedStyle parent;
        ComputedStyle style = inherited_style(parent);
        style.font_size = -1;
        resolver.apply_font_size(style, parent, declaration);
        return style.font_size >= 0;
    }
    return applying_changes_style(resolver, perturbed_style_baseline(), declaration);
}

namespace {

// <supports-condition> = not <supports-in-parens>
//                       | <supports-in-parens> [ and <supports-in-parens> ]*
//                       | <supports-in-parens> [ or <supports-in-parens> ]*
// <supports-in-parens>  = ( <supports-condition> ) | <supports-feature> | <general-enclosed>
// <supports-feature>    = ( <declaration> ) | selector( <complex-selector> )
// css-conditional-3 §6, over a prelude's already-parsed component values —
// nested parentheses are already a tree here (SimpleBlock), so unlike
// @media's own evaluator this never has to re-flatten to tokens to find a
// matching close paren. A parenthesized group is a nested condition or a
// declaration purely by which one its own contents actually parse as, with
// backtracking: <general-enclosed> is the fallback when neither does, and
// is always unsupported (false), never a hard failure.
class SupportsParser {
public:
    explicit SupportsParser(std::vector<ComponentValue> const& values)
        : m_values(values)
    {
    }

    // nullopt: the input is not a well-formed <supports-condition> at all
    // (a bare token where an <in-parens> belongs, or "A and B or C" with no
    // parentheses to say which combinator binds first) — a failure that
    // invalidates whatever contains it, unlike an in-parens the grammar
    // accepts but that simply turns out unsupported.
    std::optional<bool> parse_condition()
    {
        skip_whitespace();
        if (peek_ident("not")) {
            ++m_pos;
            skip_whitespace();
            std::optional<bool> const operand = parse_in_parens();
            return operand ? std::optional<bool>(!*operand) : std::nullopt;
        }
        std::optional<bool> result = parse_in_parens();
        if (!result)
            return std::nullopt;
        std::optional<bool> want_and; // unset until the first and/or is seen
        while (true) {
            skip_whitespace();
            bool const is_and = peek_ident("and");
            bool const is_or = !is_and && peek_ident("or");
            if (!is_and && !is_or)
                break;
            if (want_and && *want_and != is_and)
                return std::nullopt; // "A and B or C": which binds first?
            want_and = is_and;
            ++m_pos;
            skip_whitespace();
            std::optional<bool> const operand = parse_in_parens();
            if (!operand)
                return std::nullopt;
            result = is_and ? (*result && *operand) : (*result || *operand);
        }
        return result;
    }

    void skip_whitespace()
    {
        while (!at_end() && m_values[m_pos].is_token(Token::Type::Whitespace))
            ++m_pos;
    }

    bool at_end() const { return m_pos >= m_values.size(); }

private:
    bool peek_ident(std::string_view name) const
    {
        return !at_end() && m_values[m_pos].is_token(Token::Type::Ident)
            && ascii_ci_equals(m_values[m_pos].token().value, name);
    }

    // One <supports-in-parens> is always exactly one component value here:
    // a parenthesized block, or a function. nullopt means the current
    // position is shaped like neither — no alternative of the grammar
    // matches at all, which (see parse_condition) is a hard failure.
    std::optional<bool> parse_in_parens()
    {
        skip_whitespace();
        if (at_end())
            return std::nullopt;
        ComponentValue const& value = m_values[m_pos];
        if (value.is_block() && value.block().open == Token::Type::OpenParen) {
            ++m_pos;
            return evaluate_parenthesized(value.block().values);
        }
        if (value.is_function() && ascii_ci_equals(value.function().name, "selector")) {
            ++m_pos;
            return selector_list_is_strictly_valid(value.function().values);
        }
        if (value.is_function() && ascii_ci_equals(value.function().name, "at-rule")) {
            ++m_pos;
            return at_rule_is_supported(value.function().values);
        }
        // font-format( <font-format> ) and font-tech( <font-tech> )
        // (css-conditional-5 §5.2, §5.3): the kinds of font file read, and
        // what is drawn from them — the layout tables, and color glyphs
        // as layers or as pictures. Gradient color glyphs, variations and
        // palettes are not, and are not claimed.
        if (value.is_function() && (ascii_ci_equals(value.function().name, "font-format") || ascii_ci_equals(value.function().name, "font-tech"))) {
            ++m_pos;
            std::vector<ComponentValue const*> const words = significant(value.function().values);
            if (words.size() != 1 || !words[0]->is_token(Token::Type::Ident))
                return false;
            static constexpr std::string_view formats[] = { "opentype", "truetype", "woff", "woff2" };
            static constexpr std::string_view techs[] = { "features-opentype", "color-colrv0", "color-sbix", "color-cbdt" };
            bool const format = ascii_ci_equals(value.function().name, "font-format");
            for (std::string_view const known : format ? std::span<std::string_view const>(formats) : std::span<std::string_view const>(techs)) {
                if (ascii_ci_equals(words[0]->token().value, known))
                    return true;
            }
            return false;
        }
        // named-feature( <ident> ) (css-conditional-5): the behaviors this
        // engine has that a property's support cannot tell, one at a time.
        if (value.is_function() && ascii_ci_equals(value.function().name, "named-feature")) {
            ++m_pos;
            std::vector<ComponentValue const*> const words = significant(value.function().values);
            return words.size() == 1 && is_ident(words[0], "anchor-position-follows-transforms");
        }
        if (value.is_function()) {
            ++m_pos;
            return false; // <general-enclosed>: some other function
        }
        return std::nullopt; // a bare token matches no <in-parens> alternative
    }

    // Inside an already-balanced "(...)": try it as a nested condition
    // first (it must consume everything inside to count), then as a
    // declaration; anything else is <general-enclosed>.
    static bool evaluate_parenthesized(std::vector<ComponentValue> const& inner)
    {
        {
            SupportsParser nested(inner);
            std::optional<bool> const result = nested.parse_condition();
            nested.skip_whitespace();
            if (result && nested.at_end())
                return *result;
        }
        if (std::optional<bool> const declared = evaluate_declaration(inner))
            return *declared;
        return false; // <general-enclosed>
    }

    // ( <declaration> ): <ident> <colon> <value>, exactly as any style
    // rule's own declaration parses, with a trailing "!important" (which
    // bears on nothing here) stripped the same way. nullopt when `inner`
    // is not even that shape.
    static std::optional<bool> evaluate_declaration(std::vector<ComponentValue> const& inner)
    {
        std::vector<ComponentValue const*> const parts = significant(inner);
        if (parts.size() < 3 || !parts[0]->is_token(Token::Type::Ident) || !parts[1]->is_token(Token::Type::Colon))
            return std::nullopt;
        std::size_t value_end = parts.size();
        if (value_end >= 4 && parts[value_end - 1]->is_token(Token::Type::Ident)
            && ascii_ci_equals(parts[value_end - 1]->token().value, "important")
            && parts[value_end - 2]->is_token(Token::Type::Delim) && parts[value_end - 2]->token().delim == U'!')
            value_end -= 2;
        if (value_end <= 2)
            return std::nullopt;
        std::vector<ComponentValue> value;
        value.reserve(value_end - 2);
        for (std::size_t i = 2; i < value_end; ++i)
            value.push_back(*parts[i]);
        return declaration_is_supported(parts[0]->token().value, value);
    }

    std::vector<ComponentValue> const& m_values;
    std::size_t m_pos = 0;
};

} // namespace

std::optional<std::vector<std::string>> layer_rule_names(std::vector<ComponentValue> const& prelude)
{
    return RuleSet::layer_names(prelude);
}

bool supports_condition_matches(std::vector<ComponentValue> const& prelude)
{
    SupportsParser parser(prelude);
    std::optional<bool> const result = parser.parse_condition();
    parser.skip_whitespace();
    return result.has_value() && *result && parser.at_end();
}

bool supports_condition_text_matches(std::string_view text)
{
    std::vector<ComponentValue> const tokens = parse_component_value_list(text);
    if (supports_condition_matches(tokens))
        return true;
    // §8's fallback: the same text again, as if it had been written with
    // parentheses around it — what makes a bare declaration ("display:
    // grid", never itself a <supports-condition>) work as CSS.supports's
    // one argument.
    SimpleBlock wrapper;
    wrapper.open = Token::Type::OpenParen;
    wrapper.values = tokens;
    std::vector<ComponentValue> const wrapped { ComponentValue { std::move(wrapper) } };
    return supports_condition_matches(wrapped);
}

StyleSet::StyleSet(std::vector<SheetSource> const& sheets, MediaContext const& media, net::Url const* document_url)
    : m_rules(std::make_unique<RuleSet>())
{
    m_rules->media = media;
    if (document_url)
        m_rules->document_url = *document_url;
    int order = 0;
    m_rules->compile_sheet(ua_stylesheet, true, order, nullptr);
    for (SheetSource const& sheet : sheets) {
        std::shared_ptr<net::Url const> const base
            = sheet.url ? std::make_shared<net::Url const>(*sheet.url) : nullptr;
        m_rules->compile_sheet(sheet.text, false, order, base, sheet.layer, sheet.layers_first, sheet.owner, sheet.scopes, sheet.user);
    }
    m_rules->finish_layers();
    m_rules->build_index();
}

StyleSet::~StyleSet() = default;
StyleSet::StyleSet(StyleSet&&) noexcept = default;
StyleSet& StyleSet::operator=(StyleSet&&) noexcept = default;

void StyleSet::set_style_attribute_check(StyleAttributeCheck check)
{
    m_rules->attribute_check = std::move(check);
    m_rules->generation = RuleSet::next_generation();
}

StyleUses const& StyleSet::uses() const { return m_rules->uses; }

std::uint64_t StyleSet::generation() const { return m_rules->generation; }

std::size_t StyleSet::rule_count() const { return m_rules->rules.size(); }

std::size_t StyleSet::universal_count() const { return m_rules->universal.size(); }

MediaContext const& StyleSet::media() const { return m_rules->media; }

bool StyleSet::same_rules_for(MediaContext const& other) const
{
    if (other.device_scale != m_rules->media.device_scale)
        return false; // every absolute length in it was scaled
    if (!(other.preferences == m_rules->media.preferences))
        return false; // the colors a scheme gives, the size text begins at
    for (auto const& [condition, matched] : m_rules->media_conditions) {
        if (media_prelude_matches(condition, other) != matched)
            return false;
    }
    return true;
}

void StyleSet::set_viewport(float width, float height)
{
    m_rules->media.width = width;
    m_rules->media.height = height;
    m_rules->generation = RuleSet::next_generation();
}

bool StyleSet::reads_containers() const { return m_rules->reads_containers; }

bool StyleSet::set_container_sizes(ContainerSizes sizes)
{
    ContainerSizes& held = m_rules->container_sizes;
    bool changed = false;
    // A container whose box came, went or changed: it and everything in it
    // are computed again by the next update, since anything inside may ask
    // it (a query, a cq length).
    auto const remark = [&](dom::Element const* element) {
        const_cast<dom::Element*>(element)->mark_style_subtree();
        changed = true;
    };
    for (auto const& [element, size] : sizes) {
        auto const was = held.find(element);
        if (was == held.end() || !(was->second == size))
            remark(element);
    }
    for (auto const& [element, size] : held) {
        if (!sizes.contains(element))
            remark(element);
    }
    held = std::move(sizes);
    return changed;
}

bool StyleSet::reads_anchors() const { return m_rules->reads_anchors; }

AnchorResult const* StyleSet::anchor_result(dom::Element const& element, int box) const { return m_rules->anchor_result(element, box); }

bool StyleSet::set_anchor_results(AnchorResults results)
{
    auto const same = [](std::shared_ptr<AnchorSettled const> const& a, std::shared_ptr<AnchorSettled const> const& b) {
        return a == b || (a && b && *a == *b);
    };
    bool changed = false;
    for (auto const& [key, result] : results) {
        AnchorResult const* const was = m_rules->anchor_result(*key.first, key.second);
        bool const moved = !same(was ? was->settled : nullptr, result.settled) || !same(was ? was->used : nullptr, result.used);
        bool const other = (was ? was->option : -1) != result.option
            || (result.option >= 0 && (was->cb_mode != result.cb_mode || was->cb_rtl != result.cb_rtl));
        if (!other && !(moved && (result.transitions || result.inherited)))
            continue;
        auto* const element = const_cast<dom::Element*>(key.first);
        // What is in the box may ask which fallback it is in.
        other ? element->mark_style_subtree() : element->mark_style_self();
        if (result.transitions)
            m_rules->transitions_waiting.insert(element);
        changed = true;
    }
    m_rules->anchor_results = std::make_shared<AnchorResults const>(std::move(results));
    return changed;
}

void StyleSet::set_settling(bool settling)
{
    m_rules->settling = settling ? RuleSet::Settling::Rounds : RuleSet::Settling::No;
}

bool StyleSet::commit_anchored()
{
    bool any = false;
    for (dom::Element const* const waiting : m_rules->transitions_waiting) {
        // (Only one the last layout has a box of: any other has none to
        // transition, and may be gone.)
        for (int box = 0; box < 4; ++box) {
            if (m_rules->anchor_result(*waiting, box)) {
                const_cast<dom::Element*>(waiting)->mark_style_self();
                any = true;
                break;
            }
        }
    }
    m_rules->transitions_waiting.clear();
    if (any)
        m_rules->settling = RuleSet::Settling::Commit;
    return any;
}

bool StyleSet::viewport_lengths() const { return m_rules->viewport_lengths != 0; }
bool StyleSet::viewport_width_lengths() const { return (m_rules->viewport_lengths & 1u) != 0; }
bool StyleSet::viewport_height_lengths() const { return (m_rules->viewport_lengths & 2u) != 0; }

StyleMap resolve_styles(dom::Document const& document, StyleSet const& set)
{
    StylesBeingComputed const computing;
    document.pointer_states_read = set.uses().pointer_states;
    return Restyler::resolve_whole(document, set, nullptr);
}

StyleMap resolve_styles(dom::Document const& document, std::vector<SheetSource> const& sheets,
    MediaContext const& media, net::Url const* document_url)
{
    return resolve_styles(document, StyleSet(sheets, media, document_url));
}

StyleMap resolve_styles(dom::Document const& document)
{
    return resolve_styles(document, collect_stylesheets(document, nullptr, {}));
}

ComputedStyle inherited_style(ComputedStyle const& parent)
{
    return Resolver::inherited_from(parent);
}

std::optional<ComputedStyle> resolve_pseudo_style(dom::Element const& element, StyleSet const& set,
    StyleMap const& styles, std::string_view pseudo)
{
    StylesBeingComputed const computing;
    auto const own = styles.find(&element);
    if (own == styles.end())
        return std::nullopt;
    std::size_t target = 0;
    if (pseudo == "before")
        target = 1;
    else if (pseudo == "after")
        target = 2;
    else if (pseudo == "first-letter")
        target = 3;
    else if (pseudo == "placeholder")
        target = 4;
    else if (pseudo == "first-line")
        target = 5;
    else if (pseudo == "marker")
        target = 6;
    else if (pseudo == "backdrop" && element.in_top_layer())
        target = 9;
    else if (pseudo == "selection")
        target = 10;
    else if (ControlPart const part = control_part_named(pseudo); has_control_part(element, part))
        target = is_control_track(part) ? 7 : 8;
    if (target == 0)
        return Resolver::inherited_from(own->second);
    Resolver resolver(*set.m_rules);
    Restyler::prepare_for_one(resolver, element, styles);
    resolver.matching_rules(element);
    ComputedStyle style = resolver.cascade_with(target, element, own->second, false, nullptr);
    if ((target == 1 || target == 2) && style.content.kind == Content::Kind::Normal)
        style.content.kind = Content::Kind::None;
    return style;
}

std::vector<AppliedRule> applied_rules(dom::Element const& element, StyleSet const& set, StyleMap const& styles)
{
    StylesBeingComputed const computing;
    if (!styles.contains(&element))
        return {};
    Resolver resolver(*set.m_rules);
    Restyler::prepare_for_one(resolver, element, styles);
    resolver.matching_rules(element);
    struct Placed {
        AppliedRule rule;
        int origin;
        int context;
        int layer;
        Specificity specificity;
        int proximity;
        int order;
    };
    std::vector<Placed> placed;
    for (Resolver::MatchedRule const& matched : resolver.matched_rules[0]) {
        CompiledRule const& rule = matched.rules->rules[matched.rule];
        if (rule.starting)
            continue;
        AppliedRule applied;
        if (rule.prelude)
            applied.selector = *rule.prelude;
        applied.declarations = *rule.declarations;
        applied.user_agent = rule.user_agent;
        applied.user = rule.user;
        if (rule.base)
            applied.sheet = *rule.base;
        auto const& marks = resolver.scratch_of(*matched.rules);
        placed.push_back({ std::move(applied), rule.user_agent ? 0 : rule.user ? 1 : 2, matched.context, rule.layer,
            marks.best[0][matched.rule], marks.proximity[0][matched.rule], rule.order });
    }
    // The strongest first, by what decides between normal declarations.
    std::stable_sort(placed.begin(), placed.end(), [](Placed const& a, Placed const& b) {
        if (a.origin != b.origin)
            return a.origin > b.origin;
        if (a.context != b.context)
            return a.context > b.context;
        if (a.layer != b.layer)
            return a.layer > b.layer;
        if (a.specificity != b.specificity)
            return a.specificity > b.specificity;
        if (a.proximity != b.proximity)
            return a.proximity < b.proximity;
        return a.order > b.order;
    });
    std::vector<AppliedRule> rules;
    rules.reserve(placed.size());
    for (Placed& one : placed)
        rules.push_back(std::move(one.rule));
    return rules;
}

std::optional<HighlightStyle> resolve_selection_style(dom::Element const& element, StyleSet const& set, StyleMap const& styles)
{
    StylesBeingComputed const computing;
    for (dom::Node const* node = &element; node; node = dom::flat_parent(*node)) {
        if (!node->is_element())
            continue;
        auto const& at = static_cast<dom::Element const&>(*node);
        auto const own = styles.find(&at);
        if (own == styles.end())
            continue;
        Resolver resolver(*set.m_rules);
        Restyler::prepare_for_one(resolver, at, styles);
        resolver.matching_rules(at);
        if (resolver.matched_rules[10].empty())
            continue;
        HighlightStyle out;
        for (Resolver::MatchedRule const& matched : resolver.matched_rules[10]) {
            for (Declaration const& declaration : *matched.rules->rules[matched.rule].declarations) {
                out.sets_color = out.sets_color || declaration.name == "color" || declaration.name == "-webkit-text-fill-color";
                out.sets_shadow = out.sets_shadow || declaration.name == "text-shadow";
            }
        }
        out.style = resolver.cascade_with(10, at, own->second, false, nullptr);
        return out;
    }
    return std::nullopt;
}

std::vector<ComputedStyle> animated_styles_at(dom::Element const& element, StyleSet const& set, StyleMap const& styles,
    std::span<double const> times)
{
    StylesBeingComputed const computing;
    std::vector<ComputedStyle> out;
    DocumentAnimations* const animations = DocumentAnimations::find(element.document());
    dom::Node const* const above = dom::flat_parent(element);
    if (animations == nullptr || above == nullptr || !above->is_element() || !styles.contains(&element))
        return out;
    auto const parent = styles.find(static_cast<dom::Element const*>(above));
    if (parent == styles.end())
        return out;
    // The resolver as one that computes this element alone has it: the
    // styles of everything above it, and their identifiers.
    Resolver resolver(*set.m_rules);
    std::vector<dom::Element const*> chain;
    for (dom::Node const* node = &element; node; node = dom::flat_parent(*node)) {
        if (node->is_element())
            chain.push_back(static_cast<dom::Element const*>(node));
    }
    for (dom::Element const* one : chain) {
        if (auto const it = styles.find(one); it != styles.end())
            resolver.map.emplace(one, it->second);
        if (one != &element) {
            for (std::uint32_t const hash : Resolver::identifier_hashes(*one))
                resolver.ancestors.push(hash);
        }
    }
    for (dom::Node const* node = element.parent(); node; node = node->parent()) {
        if (node->is_element() && std::find(chain.begin(), chain.end(), node) == chain.end()) {
            for (std::uint32_t const hash : Resolver::identifier_hashes(static_cast<dom::Element const&>(*node)))
                resolver.ancestors.push(hash);
        }
    }
    if (auto const root = styles.find(chain.back()); root != styles.end())
        resolver.root_font_size = root->second.font_size, resolver.root_line = root->second.line_height,
                resolver.root_vertical = is_vertical(root->second.writing_mode);
    resolver.matching_rules(element);
    ComputedStyle const base = resolver.cascade_with(0, element, parent->second, true, nullptr);
    Resolver::KeyframeContext context(resolver, base, parent->second, 0, element);
    // The animations are read as their timelines stand at each time, and the
    // document's own frame time put back: nothing of theirs is changed.
    std::optional<double> const now = animations->now;
    out.reserve(times.size());
    for (double const time : times) {
        animations->now = time;
        std::vector<AnimatedProperty> animated = animations->sample(element, PseudoElement::None, base, context, false);
        std::vector<AnimatedProperty> const transitioned = animations->sample(element, PseudoElement::None, base, context, true);
        if (animated.empty() && transitioned.empty()) {
            out.push_back(base);
            continue;
        }
        Resolver::AnimatedLayers const layers { &animated, &transitioned };
        out.push_back(resolver.cascade_with(0, element, parent->second, true, &layers));
    }
    animations->now = now;
    return out;
}

}
