#pragma once

// Selectors (selectors-4, the reader-web subset): parsing from a rule
// prelude's component values, specificity, and matching against the DOM.
//
// Supported: type, universal, class, id; attribute selectors with every
// matcher and the i/s flags; descendant/child/sibling combinators; selector
// lists; :not/:is/:where (forgiving inside :is/:where); :has with relative
// selectors, and :scope for what it is relative to; :nth-child and
// :nth-last-child with `of S`; the structural
// pseudo-classes incl. an+b; pseudo-elements parse (::before et al) but
// never match until generated content lands. An unknown pseudo makes the
// selector invalid, which invalidates its whole list — the spec's behavior.

#include "css/Parser.h"

#include <compare>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::dom {
class Element;
class Node;
}

namespace sashfold::css {

struct Specificity {
    int a = 0; // ids
    int b = 0; // classes, attributes, pseudo-classes
    int c = 0; // types, pseudo-elements

    friend auto operator<=>(Specificity const&, Specificity const&) = default;
    Specificity operator+(Specificity const& other) const
    {
        return { a + other.a, b + other.b, c + other.c };
    }
};

// The pieces of a control that a page may style by the pseudo-elements the
// engines agree on (css-forms-1 is still to name them for all).
enum class ControlPart : std::uint8_t {
    None,
    SliderTrack,
    SliderThumb,
    ProgressBar,
    ProgressValue,
    MeterBar,
    MeterOptimum,
    MeterSuboptimum,
    MeterEvenLess,
    SwatchWrapper,
    Swatch,
    SpinButton,
    SearchCancel,
    PickerIndicator,
    FileButton,
};

struct ComplexSelector;

struct SelectorList {
    std::vector<ComplexSelector> selectors;
};

struct AttributeSelector {
    enum class Match {
        Presence, // [attr]
        Exact, // [attr=v]
        Includes, // [attr~=v]
        Dash, // [attr|=v]
        Prefix, // [attr^=v]
        Suffix, // [attr$=v]
        Substring, // [attr*=v]
    };
    std::string name; // lowercased (HTML documents)
    // dom::attribute_name_bit of the name, which an element without the
    // attribute lacks; 0 when not worked out, which tests nothing.
    std::uint64_t name_bit = 0;
    Match match = Match::Presence;
    std::string value;
    bool case_insensitive = false; // [attr=v i]
    bool case_sensitive = false; // [attr=v s]: not even an HTML attribute whose values ignore case
};

struct SimpleSelector {
    enum class Kind {
        Universal,
        Type,
        Class,
        Id,
        Attribute,
        PseudoClass,
        PseudoElement,
    };
    enum class PseudoKind {
        None,
        // structural, matched statically
        Root,
        Empty,
        FirstChild,
        LastChild,
        OnlyChild,
        FirstOfType,
        LastOfType,
        OnlyOfType,
        NthChild,
        NthLastChild,
        NthOfType,
        NthLastOfType,
        AnyLink,
        Link,
        // logical
        Scope, // what a :has() argument is relative to (internal)
        ScopeRoot, // :scope, and `&` outside a nested rule: the scoping root
        Has,
        Not,
        Is,
        Where,
        // the states the document and the form controls hold (selectors-4
        // §9-§14), and :defined
        Hover,
        Active,
        Focus,
        FocusWithin,
        FocusVisible,
        Target,
        Fullscreen,
        Checked,
        Indeterminate,
        Default,
        Disabled,
        Enabled,
        Required,
        Optional,
        ReadOnly,
        ReadWrite,
        PlaceholderShown,
        Valid,
        Invalid,
        InRange,
        OutOfRange,
        Open,
        Defined,
        PopoverOpen,
        Modal,
        // The browser's own sheet's alone: details with no summary child, which
        // show one the browser writes (HTML §15.5.5).
        BareDetails,
        Lang, // :lang(), its list in `languages`
        Dir, // :dir(), `languages` holds the one direction
        State, // :state(), `languages` holds the custom state's name
        // css-scoping-1 §3.2: the shadow host, from inside its shadow tree —
        // :host, :host(<compound>) with the compound in `argument`, and
        // :host-context(<compound>) for the host or anything above it.
        Host,
        HostContext,
        // valid selectors that match nothing here: :visited, the autofill,
        // a modal or popover, a user-interaction state, a vendor name
        NeverMatches,
    };

    Kind kind = Kind::Universal;
    PseudoKind pseudo = PseudoKind::None;
    std::string name; // type/class/id/attribute-less display name, pseudo name lowercased
    AttributeSelector attribute; // Kind::Attribute
    // :not/:is/:where and :has take a selector list; :nth-child and
    // :nth-last-child take the `of S` one, which counts their siblings.
    // Shared and never changed once read: the `&` of every rule nested in
    // one parent holds that parent's list, which is read once.
    std::shared_ptr<SelectorList const> argument;
    int nth_a = 0; // :nth-*(an+b)
    int nth_b = 0;
    std::vector<std::string> languages; // :lang() ranges, lower case; :dir()'s direction; :state()'s name
};

struct CompoundSelector {
    std::vector<SimpleSelector> simples;
};

enum class Combinator {
    Descendant,
    Child, // >
    NextSibling, // +
    SubsequentSibling, // ~
};

struct ComplexSelector {
    // The pseudo-element the selector addresses, if any: ::before, ::after
    // and ::first-letter are taken out of the last compound at parse time,
    // so that the rest of the selector matches the originating element and
    // the cascade files the rule under that box; other pseudo-elements stay
    // in the compound and never match.
    enum class PseudoElement : std::uint8_t {
        None,
        Before,
        After,
        FirstLetter,
        FirstLine, // css-pseudo-4 §2.3: the block's first formatted line
        // css-pseudo-4 §4.4: the text a field shows while it holds none.
        Placeholder,
        // css-lists-3 §3.1: a list item's marker box.
        Marker,
        // css-position-4 §3.4: the box behind an element of the top layer.
        Backdrop,
        // css-pseudo-4 §3: the selected text of an element.
        Selection,
        // css-scoping-1 §3.3 and css-shadow-parts-1: the rest of the
        // selector matches a slot, or a shadow host, and the rule styles
        // the elements assigned to that slot which match `slotted`, or the
        // elements of that host's shadow tree whose part attribute has
        // every name in `parts` and which are in the states `part_states`
        // names (`::part(tab):hover`).
        Slotted,
        Part,
        // A piece of a control the page may style (`control_part`).
        ControlPart,
    };

    // compounds.size() == combinators.size() + 1; combinators[i] joins
    // compounds[i] and compounds[i+1]. Matching is right-to-left.
    std::vector<CompoundSelector> compounds;
    std::vector<Combinator> combinators;
    Specificity specificity;
    PseudoElement pseudo_element = PseudoElement::None;
    std::shared_ptr<SelectorList const> slotted;
    std::vector<std::string> parts;
    std::vector<SimpleSelector> part_states;
    ControlPart control_part = ControlPart::None;
};

// Parses a rule prelude as a selector list. nullopt when any selector in the
// list is invalid (the caller drops the rule).
std::optional<SelectorList> parse_selector_list(std::vector<ComponentValue> const& prelude);

// A nested style rule's prelude (css-nesting-1 §2): a relative selector
// list, each selector made absolute against the parent rule's list. `&`
// stands for that list as :is() would; a selector that opens with a
// combinator, or writes no `&` at all, gets `& ` (or `& <combinator>`) in
// front. nullopt when any selector is invalid.
std::optional<SelectorList> parse_nested_selector_list(
    std::vector<ComponentValue> const& prelude, SelectorList const& parent);

// A style rule's prelude inside an @scope block, and an @scope's <scope-end>
// (css-cascade-6 §3.5.3): a relative selector list, each selector relative
// to the scoping root. `&` and :scope are that root — `&` weighing nothing —
// and a selector that opens with a combinator, or writes neither, gets `& `
// (or `& <combinator>`) in front. nullopt when any selector is invalid.
std::optional<SelectorList> parse_scoped_selector_list(std::vector<ComponentValue> const& prelude);

// Whether `&` is written anywhere in a selector's component values: such a
// selector is not relative unless it opens with a combinator.
bool selector_writes_nesting(std::vector<ComponentValue> const& values);

// The list `&` alone, read as in an @scope block: what the declarations
// written straight into one apply to (§3.5.6).
SelectorList const& scoping_root_selector_list();

// An @scope rule's prelude (§3.5.2): where its scopes start, if it says,
// and where they stop. Neither may address a pseudo-element.
struct ScopeBoundaries {
    std::optional<SelectorList> start;
    std::optional<SelectorList> end;
};
// nullopt when the prelude is not `[(<scope-start>)]? [to (<scope-end>)]?`.
// <scope-start> is relative to what the rule is nested in (§3.5.5):
// `in_scope` says that is another @scope block, to whose scoping root it is
// relative as a scoped rule's selector is; otherwise `nest_parent` is the
// list of the style rule around it, if there is one, which `&` stands for.
std::optional<ScopeBoundaries> parse_scope_boundaries(std::vector<ComponentValue> const& prelude,
    SelectorList const* nest_parent = nullptr, bool in_scope = false);

// The element `:scope` (and `&` in a rule nested in nothing) means while
// the current thread matches: the root of an @scope, or nothing, which is
// the document's root element. Set and restored by the caller.
void set_scope_root(dom::Element const* root);
dom::Element const* scope_root();

// The shadow root whose sheets the selectors being matched on the current
// thread come from, or null for the document's: inside it :host is its
// host, which no other simple selector matches, and a combinator walks from
// the tree's topmost elements up to that host. Set and restored by the caller.
void set_shadow_scope(dom::Node const* shadow_root);
dom::Node const* shadow_scope();

// Whether an element is one a ::slotted() or ::part() selector styles:
// the argument of ::slotted(), or the names and the states of ::part().
bool matches_slotted(ComplexSelector const& selector, dom::Element const& element);
bool matches_part(ComplexSelector const& selector, dom::Element const& element);

// @supports selector(...) (css-conditional-3 §6): true when `prelude` is
// exactly one complex selector, valid down to every :is()/:where() argument
// with none of their usual forgiveness for a piece that fails to parse.
bool selector_list_is_strictly_valid(std::vector<ComponentValue> const& prelude);

// True when the element matches any selector of the list; `matched` (when
// given) receives the specificity of the best matching selector.
bool matches(SelectorList const& list, dom::Element const& element, Specificity* matched = nullptr);
bool matches(ComplexSelector const& selector, dom::Element const& element);

// A name each selector of a list needs its subject to carry — an id, else
// a class, else a type of its rightmost compound, by dom::folded_name_hash —
// so that a search of many elements rules most of them out before matching.
// Without one (a selector whose rightmost compound names none of them),
// it rules nothing out.
class SubjectNames {
public:
    explicit SubjectNames(SelectorList const& list);
    // False only when the element cannot match the list.
    bool may_match(dom::Element const& element) const;

private:
    enum class Kind : std::uint8_t { Id, Class, Type };
    struct Need {
        Kind kind;
        std::uint32_t hash;
    };
    std::vector<Need> m_needs;
    bool m_rules_out = true;
};

// True when the element matches every simple selector of the compound but
// its :has() ones, and those holding one in their arguments (:not(:has())):
// an element a :has() in the compound is tested on.
bool matches_compound_but_has(CompoundSelector const& compound, dom::Element const& element);
// One simple selector's answer for the element (a :has() among them).
bool matches_simple_selector(SimpleSelector const& simple, dom::Element const& element);

// Whether a simple selector is a :has() or holds one in its arguments.
bool contains_has(SimpleSelector const& simple);

// Whether the element is in the state a pseudo-class with no argument
// names (:hover, :checked, :disabled...): what an invalidation asks of an
// element whose state may have turned.
bool element_in_state(SimpleSelector::PseudoKind kind, dom::Element const& element);

// The piece of a control a pseudo-element's name (without its colons) is for;
// None for any other name.
ControlPart control_part_named(std::string_view name);
// Whether an element is a control that has such a piece now: a meter's value
// goes by three names, one for each of how good it is.
bool has_control_part(dom::Element const& element, ControlPart part);
// Whether the piece is what the control's moving part or button is drawn on
// (a slider's track), rather than that part.
bool is_control_track(ControlPart part);

// A field a reader types text into: a textarea, or an input of a type that
// takes a placeholder.
bool takes_text(dom::Element const& element);

// The language an element itself declares (HTML §3.2.6.2): its lang
// attribute in the XML namespace, else its lang attribute in no namespace;
// nullopt when it has neither. An empty value is a declaration too: the
// language is unknown from there down.
std::optional<std::string_view> declared_language(dom::Element const& element);

}
