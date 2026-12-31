#pragma once

// The cascade: UA stylesheet + document <style> sheets + style attributes,
// ordered by importance, origin, specificity, and source order; inheritance
// and value computation produce a ComputedStyle per element.

#include "css/AnchorStyle.h"
#include "css/ColorSpaces.h"
#include "css/ComputedStyle.h"
#include "css/ContainerQueries.h"
#include "css/PropertyAliases.h"
#include "css/Stylesheets.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sashfold::dom {
class Document;
class Element;
}

namespace sashfold::css {

using StyleMap = std::unordered_map<dom::Element const*, ComputedStyle>;

// Whether a style="" attribute may apply to its element (the page's
// Content Security Policy says); an attribute refused is not there.
using StyleAttributeCheck = std::function<bool(dom::Element const& element, std::string_view text)>;

struct RuleSet;

// What a set's selectors can read besides the element they end on and its
// ancestors, which decides how far a change to one element can reach:
// sibling combinators and the `of S` counts read the siblings before it
// (their attributes as much as their number), the positional pseudo-classes
// its place among them, :empty its children, :has() anything below or after
// it, and ::first-letter styles are handed down past the element that asks.
struct StyleUses {
    // A reach along the siblings that takes in every one (a ~ among them).
    static constexpr std::uint8_t every_sibling = 255;
    bool sibling_combinators = false; // + and ~
    bool positional = false; // :nth-*, :first-/:last-/:only-child and -of-type
    // Either of those in a compound before the subject's (or inside :has()):
    // what is inside an element then reads its place or its siblings, so a
    // child coming or going reaches into the others, not only them.
    bool positional_above = false;
    bool siblings_above = false;
    // Which of those children: the features (keys as in RuleSet's reach:
    // ".class", "#id", "[attribute", a bare type name, lowercased) of the
    // compound such a selector reaches its subject's ancestors through
    // (`div` in `h1 + div span` and in `div:nth-child(odd) span`); any child
    // when that compound names none, or the read is inside :has() or in an
    // argument tested on another element.
    bool places_reach_any = false;
    std::unordered_set<std::string> places_reach;
    // Which children a child coming or going can move the place of, starting
    // from the ones beside where it came or went (their `siblings` mark):
    // those themselves for :first-child, :last-child and :only-child; the
    // ones up to `sibling_reach` on through a run of +; every one after them
    // that has a feature of `places_forward` where a place is counted from
    // the first child (:nth-child, :nth-of-type, :first-of-type) or a run
    // of + and ~ holds a ~, and every one before them with a feature of
    // `places_backward` where it is counted from the last (:nth-last-child,
    // :last-of-type). The features are those of the compound that reads the
    // place, or that the run ends on (reach keys, as places_reach); any
    // child's when that compound names none.
    bool places_forward_any = false;
    std::unordered_set<std::string> places_forward;
    bool places_backward_any = false;
    std::unordered_set<std::string> places_backward;
    std::uint8_t sibling_reach = 0;
    bool nth_of = false; // :nth-child(An+B of S), :nth-last-child(... of S)
    // An S that reads what is inside the element it tests (:has(), :dir(),
    // :empty): a change inside a sibling can then move the others' places
    // among what S matches, as a change to the sibling itself always can.
    bool nth_of_reads_inside = false;
    bool empty = false; // :empty
    // :empty in a compound before the subject's, or inside :has() or an
    // argument tested on another element: what is inside an element whose
    // children changed may read its emptiness, not only the element itself.
    bool empty_above = false;
    // Which elements whose children changed then reach into what they hold:
    // the features of the compound that reads :empty, or of the compound an
    // argument holding it is tested on; any when it names none.
    bool empty_reach_any = false;
    std::unordered_set<std::string> empty_reach;
    bool has = false; // :has()
    // A :has() whose answer a change can turn for an element other than an
    // ancestor of the changed one or an element before one of those: outside
    // the compound that names the subject (or an anchor), or inside another
    // :has().
    bool has_beyond_ancestors = false;
    // A :has() whose argument starts beside the element (`:has(+ x)`,
    // `:has(~ x y)`): a change turns it for the elements before the changed
    // one or before one of its ancestors, among their siblings.
    bool has_siblings = false;
    // How many elements back such a change reaches: the longest run of `+`
    // its arguments start with (`:has(+ a + b c)` two), or every element
    // before it when one starts with a `~` among them.
    std::uint8_t has_sibling_reach = 0;
    // A :has() on an anchor that the rest of its selector leaves by + or ~:
    // what is computed again for an anchor is computed for the elements
    // after it among its siblings too.
    bool has_anchor_siblings = false;
    bool first_letter = false; // ::first-letter
    // :placeholder-shown, :valid/:invalid, :in-range/:out-of-range: what a
    // control's typed value turns, so a keystroke restyles it.
    bool control_values = false;
    bool directions = false; // :dir()
    bool pointer_states = false; // :hover, :active
};

// The UA stylesheet and the author sheets, in order, parsed, compiled and
// indexed once for a media context: the part of style resolution that does
// not depend on the document's elements. Build it when a page's sheets
// arrive or its viewport changes; resolve as often as needed.
class StyleSet {
public:
    // `document_url` is the base for the URLs in style attributes and
    // presentational hints; a sheet's own URLs resolve against the sheet.
    StyleSet(std::vector<SheetSource> const& sheets, MediaContext const& media = {},
        net::Url const* document_url = nullptr);
    ~StyleSet();
    StyleSet(StyleSet&&) noexcept;
    StyleSet& operator=(StyleSet&&) noexcept;

    std::size_t rule_count() const;
    // Selectors no element can be spared testing: the ones whose rightmost
    // compound names no id, class or type. A perf figure, not a feature.
    std::size_t universal_count() const;
    MediaContext const& media() const;
    // Whether the set would hold the same rules compiled for `other`: the
    // same scale, and every @media condition it met coming to what it came
    // to. A window changing size crosses a breakpoint now and then; between
    // two of them the sheets need not be read again, only told the size
    // (set_viewport), which the viewport units are taken against.
    bool same_rules_for(MediaContext const& other) const;
    void set_viewport(float width, float height);
    // Whether the last resolve_styles against this set took any length
    // against the viewport (vw, vh, vmin, vmax). When it did not, and the
    // rules are the same, the styles are the same at any size.
    bool viewport_lengths() const;
    // The same by side: against the viewport's width (vw, vmin, vmax), and
    // against its height (vh, vmin, vmax). A window made wider changes no
    // style that measured only its height.
    bool viewport_width_lengths() const;
    bool viewport_height_lengths() const;
    // Container queries (css-conditional-5): whether the last resolution
    // against the set asked a query container anything — a query or a cq
    // length — and so whether a layout must measure the containers.
    bool reads_containers() const;
    // The query containers' content boxes as a layout left them. Each one
    // whose box differs from what the set held is marked, with everything
    // in it, to be computed again by the next update_styles; the answer is
    // whether any did, i.e. whether styles and layout must go round again.
    bool set_container_sizes(ContainerSizes sizes);
    // Anchor positioning's half of the same exchange (css-anchor-position-1
    // §9): whether any style asked an anchor or has fallbacks; where layout
    // put those boxes, which marks the ones whose style that changes; and
    // where it put one of them (`box` as AnchorResults numbers them).
    bool reads_anchors() const;
    bool set_anchor_results(AnchorResults results);
    AnchorResult const* anchor_result(dom::Element const& element, int box) const;
    // An update between two layouts of one exchange compares with the
    // styles from before the exchange, and an anchored box starts no
    // transition until layout has nothing more to say: `commit_anchored`
    // marks the ones that waited and says whether any did.
    void set_settling(bool settling);
    bool commit_anchored();
    // The page's say on style attributes, asked for each one at every
    // resolution; none set means every attribute applies.
    void set_style_attribute_check(StyleAttributeCheck check);
    StyleUses const& uses() const;
    // A number no other set, and no earlier state of this one, has had: it
    // moves whenever what the set computes could change (a new viewport, a
    // new say on style attributes), so styles kept from before are known
    // to be from another set.
    std::uint64_t generation() const;

private:
    friend StyleMap resolve_styles(dom::Document const& document, StyleSet const& set);
    friend std::optional<ComputedStyle> resolve_pseudo_style(dom::Element const& element, StyleSet const& set,
        StyleMap const& styles, std::string_view pseudo);
    friend std::vector<struct AppliedRule> applied_rules(dom::Element const& element, StyleSet const& set, StyleMap const& styles);
    friend std::optional<struct HighlightStyle> resolve_selection_style(dom::Element const& element, StyleSet const& set, StyleMap const& styles);
    friend std::vector<ComputedStyle> animated_styles_at(dom::Element const& element, StyleSet const& set, StyleMap const& styles,
        std::span<double const> times);
    friend struct Restyler;
    std::unique_ptr<RuleSet> m_rules;
};

// What update_styles keeps between runs beside the map it brings up to
// date: which document and which state of which set the map is for, how far
// along the document's style clock it has read, and the styles of the root
// and body as the cascade gave them, before the viewport took their
// overflow and the root took body's writing mode. Its holder keeps it with
// the map and hands both over together; a fresh record makes the next
// update compute everything.
struct StyleRecord {
    dom::Document const* document = nullptr;
    std::uint64_t set_generation = 0;
    std::uint32_t read_at = 0;
    int quirks = -1;
    dom::Element const* root = nullptr;
    dom::Element const* body = nullptr;
    std::optional<ComputedStyle> root_cascaded;
    std::optional<ComputedStyle> body_cascaded;
    // The ::first-letter styles handed down to elements that did not ask
    // for one, each with the style it was given: one an update did not
    // compute again still holds it, and gives it up before they are handed
    // down anew.
    std::vector<std::pair<dom::Element const*, std::shared_ptr<ComputedStyle const>>> handed_first_letters;
    // The elements whose own cascade gave them a ::first-letter or a
    // ::first-line style when they were last computed (one that has left
    // the tree since may linger), and whether the last resolution had any:
    // with none now and none then there is nothing to hand down or to take
    // back, and an update passes over the two walks of the document that
    // do it.
    std::unordered_set<dom::Element const*> first_style_owners;
    bool first_styles_live = false;
    // What each :has() of the anchors an element matches answered for it
    // when it was last an ancestor of a change, stamped with the style clock
    // then: the next change below it computes its subtree again only when an
    // answer turned. Kept for one set of rules (cleared by a whole resolve).
    struct HasAnswers {
        std::uint32_t at = 0;
        std::vector<std::pair<void const*, bool>> answers;
        bool turned = false; // what the update at `at` found, for its other changes below
        void const* style = nullptr; // the element's style entry then: another element at the same address has another
    };
    std::unordered_map<dom::Element const*, HasAnswers> has_answers;
};

// How an update went: how many elements it computed, whether it computed
// the whole document, and why when it did.
struct RestyleOutcome {
    std::size_t computed = 0;
    bool whole = false;
    std::string_view reason;
    // Whether the boxes laid out before may no longer stand: true after a
    // whole restyle, an element added or removed, or a change to anything
    // but what is painted. When false, `repainted` names the elements whose
    // paint alone changed, their styles updated where they were kept (the
    // boxes' style pointers stay good). A tree change that touched no style
    // (a text node's data) is not seen here: the caller knows of those.
    bool layout = true;
    std::vector<dom::Element const*> repainted;
    // What first made `layout` true in an incremental update, for a trace:
    // the element and the field.
    std::string moved;
    // Whether the change reached boxes that no element below names (the
    // counters walked again, a ::first-line style made anew, a
    // ::first-letter or ::first-line style handed down to another element):
    // a layout that keeps boxes across layouts then lets go of all of them
    // (layout::LayoutCache).
    bool boxes_reset = false;
    // Every element computed again whose style is not what it was in any
    // way, or that had none: what a painter that keeps pictures of the
    // page paints again (ui's bands), and what a layout that keeps boxes
    // across layouts drops. Not filled by a whole update.
    std::vector<dom::Element const*> changed;
};

// Brings `styles` up to date with the document: the elements the style
// marks say changed since `record` was last read, and what those changes
// can reach, are computed again against their parents' current styles;
// every other element keeps its style as it was. What cannot be bounded,
// or was never computed, is computed whole as resolve_styles does, and
// the outcome says so.
RestyleOutcome update_styles(dom::Document const& document, StyleSet const& set, StyleMap& styles, StyleRecord& record);
// The time the updates so far spent asking whether :has() answers turned (a trace's).
double has_turned_ms();
// With SASHFOLD_CHECK_RESTYLE=1, every incremental update is compared with a
// whole resolution of the document: how many were, and how many elements'
// styles differed (each also told on stderr as "restyle check: ...").
struct RestyleCheckCounts {
    std::uint64_t checks = 0;
    std::uint64_t differences = 0;
};
RestyleCheckCounts restyle_check_counts();

// Styles shared between elements during a resolution: the cascades taken
// from another element's, the cascades kept for others to take, and the
// taken ones the check found to differ from the element's own.
struct StyleSharingCounts {
    std::uint64_t shared = 0;
    std::uint64_t kept = 0;
    std::uint64_t wrong = 0;
    // The cascades that could not be shared, by why.
    std::vector<std::pair<std::string_view, std::uint64_t>> unshared;
};
StyleSharingCounts style_sharing_counts();
// 0: every element cascades for itself. 1: styles are shared (the default;
// SASHFOLD_STYLE_SHARING=0 turns it off). 2: shared, and every shared style
// is checked against the element's own cascade, a difference reported on
// stderr and counted (SASHFOLD_CHECK_STYLE_SHARING=1).
void set_style_sharing(int mode);

// Resolves the document from scratch and compares every element's style
// with the one `styles` holds, field by field: the first element that is
// missing, kept though it is not in the tree, or different, with the
// field; nullopt when the two agree. What makes an update's bounds
// checkable.
std::optional<std::string> check_incremental(dom::Document const& document, StyleSet const& set, StyleMap const& styles);

// The first field, by name, in which two computed styles differ: lists by
// what they hold, custom properties by the values an element sees.
std::optional<std::string_view> first_style_difference(ComputedStyle const& a, ComputedStyle const& b);
// The same, leaving out the fields named in `allowed`: whether two styles
// differ in anything else.
std::optional<std::string_view> first_style_difference_beyond(
    ComputedStyle const& a, ComputedStyle const& b, std::span<std::string_view const> allowed);

// Whether two sets of custom properties give an element the same values.
bool same_custom_properties(CustomProperties const& a, CustomProperties const& b);

// Matches every element against the set, cascades with the style=""
// attributes, and computes styles (subtrees under display:none still get
// entries).
StyleMap resolve_styles(dom::Document const& document, StyleSet const& set);

// The same, building the set for this one resolution.
StyleMap resolve_styles(dom::Document const& document, std::vector<SheetSource> const& sheets,
    MediaContext const& media = {}, net::Url const* document_url = nullptr);

// The same over the document's <style> elements alone: nothing is fetched.
StyleMap resolve_styles(dom::Document const& document);

// The computed style of one of an element's pseudo-elements, for a script
// that asks (getComputedStyle(element, "::before"), CSSOM §9): the rules the
// set has for that pseudo-element of the element, cascaded over the
// element's style in `styles` as the parent, without starting or sampling
// animations. `pseudo` is the name, lower case, without colons; before,
// after, first-letter, first-line, placeholder, marker, backdrop and
// selection are cascaded, any other takes what it inherits, since no rule
// addresses those here. content: normal on ::before and ::after computes to
// none (css-content-3 §2). nullopt when `styles` holds no style for the
// element.
std::optional<ComputedStyle> resolve_pseudo_style(dom::Element const& element, StyleSet const& set,
    StyleMap const& styles, std::string_view pseudo);

// What the page's ::selection rules make of an element's selected text: the
// rules for the element itself, else those of the nearest element around it
// that has any (css-pseudo-4 §3.5: a highlight inherits its parent's).
// nullopt when no rule says anything.
struct HighlightStyle {
    ComputedStyle style;
    bool sets_color = false; // the rules say the color, currentColor included
    bool sets_shadow = false;
};
std::optional<HighlightStyle> resolve_selection_style(dom::Element const& element, StyleSet const& set, StyleMap const& styles);

// One style rule that applies to an element, as its sheet wrote it.
struct AppliedRule {
    std::vector<ComponentValue> selector; // empty for declarations nested in another rule
    std::vector<Declaration> declarations;
    bool user_agent = false;
    bool user = false;
    std::optional<net::Url> sheet;
};
// The rules that apply to an element itself, not to its pseudo-elements, the
// strongest first. Its style attribute is not among them. Nothing is computed
// again and nothing kept: it is what a reader is shown.
std::vector<AppliedRule> applied_rules(dom::Element const& element, StyleSet const& set, StyleMap const& styles);

// What an element's animations and transitions make of its style at other
// times: for each of `times` (its document's frame time, in ms as its
// timelines read it), the cascade over the element's rules with what its
// animations come to then. It reads only: no animation is started, moved or
// ended, and the document's own frame time is as it was afterwards. What a
// host reads to show a box that an animation moves without asking the page
// again at every frame. Empty when the element has no style in `styles`, no
// parent element, or its document no animations.
std::vector<ComputedStyle> animated_styles_at(dom::Element const& element, StyleSet const& set, StyleMap const& styles,
    std::span<double const> times);

// The style an anonymous box takes under `parent`: the inherited
// properties from it, every other at its initial value. Layout makes the
// boxes the specification generates around misplaced content this way.
ComputedStyle inherited_style(ComputedStyle const& parent);

// A color as CSS writes one — a hex color, a name, rgb(), hsl() and the
// rest of what a declaration's value may hold — from text that is nothing
// else; nullopt for anything more or less. For what reads colors outside a
// stylesheet: a browser theme's manifest writes its colors this way.
std::optional<Color> parse_color_text(std::string_view text, Color current = Color { 0, 0, 0, 255 });
// The same color with what sRGB cannot hold kept: sRGB-encoded components
// that may run past 0..1.
std::optional<ColorF> parse_color_text_wide(std::string_view text, Color current = Color { 0, 0, 0, 255 });
// Whether the color is written past the legacy sRGB syntaxes
// (is_non_legacy_color).
bool is_non_legacy_color_text(std::string_view text);
// Whether a name is one of the system colors (css-color-4 §6.2).
bool is_system_color_name(std::string_view name);

// A number, or a percentage (0 to 100 for 0% to 100%), as a value may write
// one: the token, or calc(), min(), max() or clamp() coming to one. For the
// values read outside a declaration's own property, such as an easing
// function's arguments.
std::optional<double> parse_number_value(ComponentValue const& value);
std::optional<double> parse_percentage_value(ComponentValue const& value);

// The font shorthand as text alone — what a canvas context's font attribute
// takes: the size (relative sizes against `parent_font_size`), the weight,
// the slant, small-caps and the family list, by the cascade's own rules;
// nullopt for a value the cascade would drop, and for the CSS-wide keywords.
struct FontShorthandValue {
    float size = 16;
    int weight = 400;
    bool italic = false;
    bool oblique = false;
    bool small_caps = false;
    int stretch = 100;
    std::vector<std::string> families;
};
std::optional<FontShorthandValue> parse_font_shorthand_text(std::string_view text, float parent_font_size, ComputedStyle const* around = nullptr);

// A `filter` value written as text (the canvas's filter attribute), its
// relative lengths measured by a font size and `current` its currentcolor;
// an empty list for `none`, nullopt for a value the cascade would drop and
// for the CSS-wide keywords.
std::optional<FilterList> parse_filter_text(std::string_view text, float font_size, Color current);

// css-conditional-3 §6: whether a @supports prelude's <supports-condition>
// holds, over its already-parsed component values — `not`/`and`/`or` of
// `( <supports-condition> )`, `( <declaration> )`, `selector( <complex-
// selector> )` and `at-rule( <at-keyword> )`, with anything else
// (<general-enclosed>) false. A declaration is supported when this engine's
// own cascade actually accepts it: not a separate list, but the resolver's
// real dispatch, tried on a scratch style (a value with var() in it, once
// the property is known).
// Used by compile_rules for the @supports at-rule, and — doubled with the
// implicit-parentheses retry §8 asks for — by CSS.supports() in
// bindings/Style.cpp.
bool supports_condition_matches(std::vector<ComponentValue> const& prelude);

// An @layer rule's prelude (css-cascade-5 §6.4.1): the layer names it lists,
// each identifiers joined by dots with nothing between. nullopt when it is
// not that; an empty list when it names nothing, which only a block may.
std::optional<std::vector<std::string>> layer_rule_names(std::vector<ComponentValue> const& prelude);

// The physical properties a flow-relative one stands for on a box of this
// style (margin-inline-start is margin-left left to right); any other name
// as itself.
std::vector<std::string> physical_property_names(std::string_view name, ComputedStyle const& style);

// Whether an attribute of an element is one of SVG's presentation
// attributes there (SVG 2 §15.2): the property of the same name, which a
// SMIL animation of the attribute then animates.
bool svg_presentation_attribute(dom::Element const& element, std::string_view name);

// Whether the cascade understands `property` and takes `value` for it, as
// CSS.supports(property, value) answers.
bool declaration_is_supported(std::string_view property, std::vector<ComponentValue> const& value);

// One declaration applied to a style by itself, as the cascade would apply
// it; one it would drop changes nothing.
void apply_declaration_alone(ComputedStyle& style, Declaration const& declaration);

// One property's computed value copied from `from` into `to`; false for a
// name the cascade does not know. And the longhands it knows.
bool copy_longhand(std::string_view name, ComputedStyle& to, ComputedStyle const& from);
std::vector<std::string_view> const& copied_longhands();

// CSS.supports(conditionText): `text` as a <supports-condition>, or else
// (§8) the same wrapped in parentheses — which is what makes a bare
// declaration like "display: grid" work, and what the two-argument form of
// CSS.supports reduces to once its caller has joined "property: value".
bool supports_condition_text_matches(std::string_view text);

// What a page wrote that the style system drops, told to the sink a host
// sets: a property it does not know ("css property", the name), an at-rule
// whose rules it skips ("css at-rule", "@name"), a rule whose selector does
// not parse ("css selector", the pseudo-class or pseudo-element that stops
// it). No sink is set unless a host asks for the census (--render --gaps).
using GapSink = std::function<void(std::string_view kind, std::string_view item)>;
void set_gap_sink(GapSink sink);

}
