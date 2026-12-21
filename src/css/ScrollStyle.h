#pragma once

// What a box says about scrolling: how it is brought into view and snapped
// to (css-scroll-snap-1), whether scripts and links glide it
// (css-overflow-3's scroll-behavior) and what happens past its end
// (css-overscroll-behavior-1). Held apart from the rest of a computed
// style, and null there while every one of these is at its initial value.

#include "css/LengthPercent.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::css {

struct ComponentValue;
struct ComputedStyle;

struct ScrollStyle {
    enum class SnapAxis : std::uint8_t { None, X, Y, Block, Inline, Both };
    enum class SnapAlign : std::uint8_t { None, Start, End, Center };
    enum class Overscroll : std::uint8_t { Auto, Contain, None, Chain };

    // scroll-margin and scroll-padding: top, right, bottom, left.
    std::array<float, 4> margin {}; // px
    std::array<LengthPercent, 4> padding { LengthPercent::auto_value(), LengthPercent::auto_value(), LengthPercent::auto_value(),
        LengthPercent::auto_value() };
    SnapAxis snap_axis = SnapAxis::None;
    bool snap_mandatory = false;
    SnapAlign snap_block = SnapAlign::None;
    SnapAlign snap_inline = SnapAlign::None;
    bool snap_stop_always = false;
    bool smooth = false; // scroll-behavior: smooth
    Overscroll overscroll_x = Overscroll::Auto;
    Overscroll overscroll_y = Overscroll::Auto;

    bool operator==(ScrollStyle const&) const = default;
};

// The box's scrolling properties, the initial ones when it wrote none.
ScrollStyle const& scroll_style_of(ComputedStyle const& style);

// Whether any box of the process ever asked to snap: what spares every other
// page the looking.
bool snapping_ever_asked();

// Changes them; a style whose every one is back at its initial value holds
// none again.
void edit_scroll_style(ComputedStyle& style, std::function<void(ScrollStyle&)> const& change);

// A length or percentage as the cascade reads one in the element's context,
// `auto` taken too when asked.
using LengthReader = std::function<std::optional<LengthPercent>(ComponentValue const& value, bool allow_auto)>;

// One declaration of these properties, physical names and shorthands.
// Whether `name` is one of them; a value it does not take changes nothing.
bool apply_scroll_property(ComputedStyle& style, std::string_view name, std::vector<ComponentValue const*> const& values,
    LengthReader const& length);

// The computed value as CSS writes it; nullopt for a name that is not one
// of these properties.
std::optional<std::string> scroll_property_text(ComputedStyle const& style, std::string_view name,
    std::function<std::string(LengthPercent const&)> const& length_text);

// The names, each with how it is copied from one style to another: the
// cascade's inherit, initial and the rest. None of them inherits.
struct ScrollPropertyCopy {
    std::string_view name;
    void (*copy)(ComputedStyle& to, ComputedStyle const& from);
};
std::vector<ScrollPropertyCopy> const& scroll_property_copies();

}
