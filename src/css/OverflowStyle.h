#pragma once

// What a box says about content that does not fit it: how its lines end
// (css-overflow-4's text-overflow and block-ellipsis), where its content is
// cut off (line-clamp and the longhands it stands for), how far past its
// edges a clipped box may still paint (overflow-clip-margin), and the markers
// and buttons a scroller may show (css-overflow-5). Held apart from the rest
// of a computed style, and null there while every one of these is at its
// initial value.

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

// One side of text-overflow (css-overflow-4 §5.1).
struct LineEnd {
    enum class Kind : std::uint8_t { Clip, Ellipsis, String, Fade };
    Kind kind = Kind::Clip;
    std::string text {}; // the string of Kind::String
    std::optional<LengthPercent> fade {}; // fade()'s argument; none for the keyword

    bool operator==(LineEnd const&) const = default;
};

struct OverflowStyle {
    enum class Continue : std::uint8_t { Normal, Collapse, WebkitLegacy, Discard };
    enum class ClipBox : std::uint8_t { Padding, Border, Content };
    enum class MarkerGroup : std::uint8_t { None, Before, After };

    // text-overflow: one value for the line's end, or the line-left one and
    // then the line-right one.
    std::array<LineEnd, 2> line_ends {};
    bool two_line_ends = false;
    // max-lines: the count, 0 for none; and whether `auto` stands beside it
    // (or alone, which is the initial value).
    int max_lines = 0;
    bool max_lines_auto = true;
    Continue continues = Continue::Normal;
    // overflow-clip-margin: top, right, bottom, left.
    struct ClipMargin {
        ClipBox box = ClipBox::Padding;
        float offset = 0; // px
        bool operator==(ClipMargin const&) const = default;
    };
    std::array<ClipMargin, 4> clip_margin {};
    // scroll-marker-group, scroll-target-group and scroll-axis-lock.
    MarkerGroup marker_group = MarkerGroup::None;
    bool marker_tabs = false;
    bool marker_mode_written = false; // `links` or `tabs` was in the value
    bool target_group = false;
    bool axis_lock_none = false;
    // scrollbar-gutter (css-overflow-3 §3.3). The bars here are overlaid on
    // what they scroll and take no room, so no gutter is ever set aside.
    enum class Gutter : std::uint8_t { Auto, Stable, StableBothEdges };
    Gutter gutter = Gutter::Auto;

    bool operator==(OverflowStyle const&) const = default;
};

// block-ellipsis (css-overflow-4 §5.2), which inherits: null in a style for
// no-ellipsis.
struct BlockEllipsis {
    bool automatic = true; // the `ellipsis` keyword
    std::string text {}; // else the string written
    bool operator==(BlockEllipsis const&) const = default;
};

// The box's overflow properties, the initial ones when it wrote none.
OverflowStyle const& overflow_style_of(ComputedStyle const& style);

// Changes them; a style whose every one is back at its initial value holds
// none again.
void edit_overflow_style(ComputedStyle& style, std::function<void(OverflowStyle&)> const& change);

// Whether the box is a line-clamp container (css-overflow-4 §6.4.1): a block
// container whose `continue` is `collapse`, or -webkit-legacy on a vertical
// -webkit-box.
bool clamps_lines(ComputedStyle const& style);

// What text-overflow shows at a line's end for a box of this direction:
// the line-left side, then the line-right one.
std::array<LineEnd const*, 2> line_ends_of(ComputedStyle const& style);
std::array<LineEnd const*, 2> line_ends_of(ComputedStyle const& style, bool rtl); // for a line that reads its own way

// A length as the cascade reads one in the element's context, with a
// percentage taken too when asked.
using OverflowLengthReader = std::function<std::optional<LengthPercent>(ComponentValue const& value, bool allow_percent)>;

// One declaration of these properties, physical names and shorthands.
// Whether `name` is one of them; a value it does not take changes nothing.
bool apply_overflow_property(ComputedStyle& style, std::string_view name, std::vector<ComponentValue const*> const& values,
    OverflowLengthReader const& length);

// The value as CSS writes it, computed or (`specified`) as it was declared;
// nullopt for a name that is not one of these properties, and an empty string
// for a shorthand that cannot say what its longhands hold.
std::optional<std::string> overflow_property_text(ComputedStyle const& style, std::string_view name, bool specified,
    std::function<std::string(LengthPercent const&)> const& length_text);

// The names, each with how it is copied from one style to another: the
// cascade's inherit, initial and the rest.
struct OverflowPropertyCopy {
    std::string_view name;
    bool inherited;
    void (*copy)(ComputedStyle& to, ComputedStyle const& from);
};
std::vector<OverflowPropertyCopy> const& overflow_property_copies();

}
