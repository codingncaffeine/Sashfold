#pragma once

// Anchor positioning's properties (css-anchor-position-1): the names a box
// is an anchor by, which anchor a positioned box goes by, the area around
// it the box is placed in, the other places to try when it does not fit,
// and when it is shown at all.

#include "css/Parser.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sashfold::dom {
class Element;
class Node;
}

namespace sashfold::css {

struct ComputedStyle;
struct AnchorSettled;
enum class WritingMode : std::uint8_t;

// position-area (§3.1) as written, kept canonical: one or two keywords,
// none for none.
struct PositionArea {
    std::string first;
    std::string second;
    bool none() const { return first.empty(); }
    bool operator==(PositionArea const&) const = default;
    std::string text() const { return first.empty() ? "none" : second.empty() ? first : first + " " + second; }
};

struct AnchorStyle {
    // The names here are tree-scoped (css-scoping-1 §3.5): each list keeps
    // the shadow root whose sheet wrote it, null for the document's.
    std::vector<std::string> names; // anchor-name; none when empty
    dom::Node const* names_tree = nullptr;
    enum class Scope : std::uint8_t { None, All, Names };
    Scope scope = Scope::None;
    std::vector<std::string> scope_names;
    dom::Node const* scope_tree = nullptr;
    // Empty for normal; auto, none, match-parent or a dashed name.
    std::string position_anchor;
    dom::Node const* position_anchor_tree = nullptr;
    PositionArea area;
    // position-try-fallbacks (§4.2): an @position-try rule by name and the
    // tactics that flip it, or a position area.
    struct Fallback {
        std::string name;
        std::uint8_t tactics = 0; // bits below, in the order written
        std::vector<std::uint8_t> order;
        PositionArea area;
        bool operator==(Fallback const&) const = default;
    };
    static constexpr std::uint8_t flip_block = 1;
    static constexpr std::uint8_t flip_inline = 2;
    static constexpr std::uint8_t flip_start = 4;
    static constexpr std::uint8_t flip_x = 8;
    static constexpr std::uint8_t flip_y = 16;
    std::vector<Fallback> fallbacks;
    dom::Node const* fallbacks_tree = nullptr;
    enum class TryOrder : std::uint8_t { Normal, MostWidth, MostHeight, MostBlockSize, MostInlineSize };
    TryOrder try_order = TryOrder::Normal;
    // position-visibility (§4.4): always, or any of these.
    static constexpr std::uint8_t anchors_valid = 1;
    static constexpr std::uint8_t anchors_visible = 2;
    static constexpr std::uint8_t no_overflow = 4;
    std::uint8_t visibility = anchors_visible;
    // The styles the @position-try rules a fallback names make of the box,
    // one per fallback (null where it names none), worked out by the cascade.
    std::vector<std::shared_ptr<ComputedStyle const>> tries;
    // Which of its fallbacks the last layout put the box in, and so which
    // this style has in it (§6.5: a chosen option is part of the cascade);
    // -1 for none. `base` is the style the options are judged by, without
    // that one and without what animates; null when this style is it.
    int applied = -1;
    std::shared_ptr<ComputedStyle const> base;

    bool operator==(AnchorStyle const& other) const;
    bool says_the_same(AnchorStyle const& other) const
    {
        return names == other.names && names_tree == other.names_tree && scope == other.scope && scope_names == other.scope_names
            && scope_tree == other.scope_tree && position_anchor == other.position_anchor && position_anchor_tree == other.position_anchor_tree
            && area == other.area && fallbacks == other.fallbacks && fallbacks_tree == other.fallbacks_tree && try_order == other.try_order && visibility == other.visibility
            && applied == other.applied;
    }
};

AnchorStyle const& anchor_style_of(ComputedStyle const& style);
void edit_anchor_style(ComputedStyle& style, std::function<void(AnchorStyle&)> const& change);

// One declaration of these properties, from a sheet of `tree` (a shadow
// root; null for the document); whether `name` is one of them.
bool apply_anchor_property(ComputedStyle& style, std::string_view name, std::vector<ComponentValue const*> const& values,
    dom::Node const* tree = nullptr);
std::optional<std::string> anchor_property_text(ComputedStyle const& style, std::string_view name, bool computed = false);
std::optional<PositionArea> parse_position_area(std::vector<ComponentValue const*> const& values);

struct AnchorPropertyCopy {
    std::string_view name;
    bool inherited;
    void (*copy)(ComputedStyle& to, ComputedStyle const& from);
};
std::vector<AnchorPropertyCopy> const& anchor_property_copies();

// Whether a style asks an anchor for any of its lengths.
bool style_reads_anchor(ComputedStyle const& style);
// The style with each of those lengths as layout settled it: px, or the
// property's initial value where no anchor answered. A length layout has
// not been asked for is left as it is.
void write_settled(ComputedStyle& style, AnchorSettled const& settled);

// The style a fallback makes of a box (§6.5.2): `from` is the box's own
// with the fallback's rule in it, `own` the box's own; the tactics flip
// it, or the fallback's position area is put in. The mode and direction
// are the containing block's. Null for a fallback that can make none.
std::shared_ptr<ComputedStyle const> position_option_style(ComputedStyle const& from, ComputedStyle const& own,
    AnchorStyle::Fallback const& fallback, WritingMode cb_mode, bool cb_rtl);

// Where layout put an anchored box, handed back to the cascade.
struct AnchorResult {
    int option = -1; // the fallback it is in; -1 for its own styles
    WritingMode cb_mode {}; // the containing block's
    bool cb_rtl = false;
    // What the anchor functions came to: those of the style the option was
    // judged by, and those of the style the box was drawn with.
    std::shared_ptr<AnchorSettled const> settled;
    std::shared_ptr<AnchorSettled const> used;
    // Whether the lengths alone matter to a style: something transitions,
    // or a child inherits them.
    bool transitions = false;
    bool inherited = false;
    // Whether its auto insets and margins are none at all, across the page
    // and down it: in a position area, and along the axis it is centered on
    // its anchor.
    bool open_across = false;
    bool open_down = false;
};
// By element and by which of its boxes: 0 its own, 1 its ::before, 2 its
// ::after, 3 its ::backdrop.
using AnchorResults = std::map<std::pair<dom::Element const*, int>, AnchorResult>;

// What anchored(fallback: ...) asks (css-anchor-position-2 §2.3): `none`,
// a fallback as position-try-fallbacks writes one, or a position area whose
// words may be `any`.
struct FallbackQuery {
    bool none = false;
    AnchorStyle::Fallback fallback;
};
std::optional<FallbackQuery> parse_fallback_query(std::vector<ComponentValue const*> const& values);
// As CSS writes it.
std::string fallback_query_text(FallbackQuery const& query);
// Whether the fallback in use is the one asked for.
bool fallback_answers(FallbackQuery const& query, AnchorStyle::Fallback const* applied, WritingMode cb_mode, bool cb_rtl,
    WritingMode own_mode, bool own_rtl);

// Which properties an @position-try rule may set (§4.3).
bool position_try_property(std::string_view name);

}
