#pragma once

// Anchor positioning's properties (css-anchor-position-1): the names a box
// is an anchor by, which anchor a positioned box goes by, the area around
// it the box is placed in, the other places to try when it does not fit,
// and when it is shown at all.

#include "css/Parser.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::css {

struct ComputedStyle;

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
    std::vector<std::string> names; // anchor-name; none when empty
    enum class Scope : std::uint8_t { None, All, Names };
    Scope scope = Scope::None;
    std::vector<std::string> scope_names;
    std::string position_anchor; // empty: auto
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

    bool operator==(AnchorStyle const& other) const
    {
        return names == other.names && scope == other.scope && scope_names == other.scope_names && position_anchor == other.position_anchor
            && area == other.area && fallbacks == other.fallbacks && try_order == other.try_order && visibility == other.visibility
            && tries.size() == other.tries.size();
    }
};

AnchorStyle const& anchor_style_of(ComputedStyle const& style);
void edit_anchor_style(ComputedStyle& style, std::function<void(AnchorStyle&)> const& change);

// One declaration of these properties; whether `name` is one of them.
bool apply_anchor_property(ComputedStyle& style, std::string_view name, std::vector<ComponentValue const*> const& values);
std::optional<std::string> anchor_property_text(ComputedStyle const& style, std::string_view name, bool computed = false);
std::optional<PositionArea> parse_position_area(std::vector<ComponentValue const*> const& values);

struct AnchorPropertyCopy {
    std::string_view name;
    bool inherited;
    void (*copy)(ComputedStyle& to, ComputedStyle const& from);
};
std::vector<AnchorPropertyCopy> const& anchor_property_copies();

// Which properties an @position-try rule may set (§4.3).
bool position_try_property(std::string_view name);

}
