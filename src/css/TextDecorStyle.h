#pragma once

// What stands beside a box's text: its emphasis marks (css-text-decor-4 §3),
// how far its decoration lines stop short of its ends and which spaces they
// pass over (§2.6 and §5), and how its ruby annotations are set (css-ruby-1
// §4). The lines themselves are in ComputedStyle.h (Decoration).

#include "css/LengthPercent.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::css {

struct ComponentValue;
struct ComputedStyle;

// text-emphasis-style: null in a style for `none`.
struct EmphasisMark {
    // Auto: a fill was written alone, and the writing mode picks the shape.
    enum class Shape : std::uint8_t { Auto, Dot, Circle, DoubleCircle, Triangle, Sesame, String };
    Shape shape = Shape::Auto;
    bool open = false;
    std::string text {}; // the string of Shape::String
    bool operator==(EmphasisMark const&) const = default;
};

// text-emphasis-position, as bits; none is `auto`. `right` goes without
// saying, so only `left` is kept.
namespace EmphasisPosition {
inline constexpr std::uint8_t Over = 1;
inline constexpr std::uint8_t Under = 2;
inline constexpr std::uint8_t Left = 4;
}

// text-decoration-skip-spaces, as bits; none is `none`.
namespace SkipSpaces {
inline constexpr std::uint8_t Start = 1;
inline constexpr std::uint8_t End = 2;
inline constexpr std::uint8_t All = 4;
}

// text-decoration-inset: null in a style for 0.
struct DecorationInset {
    bool automatic = false;
    LengthPercent start {};
    LengthPercent end {};
    bool operator==(DecorationInset const&) const = default;
};

// The part a box plays in a ruby (css-ruby-1 §2).
enum class RubyRole : std::uint8_t { None, Ruby, Base, Text, BaseContainer, TextContainer };
enum class RubyAlign : std::uint8_t { SpaceAround, Start, Center, SpaceBetween };
enum class RubyMerge : std::uint8_t { Separate, Merge, Auto };
enum class RubyOverhang : std::uint8_t { Auto, Spaces };
enum class RubyPosition : std::uint8_t { Alternate, AlternateUnder, Over, Under, InterCharacter };

// The mark drawn beside each character, as text; empty for none. A shape
// left to the writing mode is a circle across the page and a sesame down it.
std::u32string emphasis_mark_text(ComputedStyle const& style);

// Whether the marks stand on the over side of the line (its right, down a
// page): what `auto` comes to follows the language of the text.
bool emphasis_over(ComputedStyle const& style);

// Whether a character takes an emphasis mark (§3.1): not a space, a control
// or punctuation, but for the signs the specification lists.
bool takes_emphasis(char32_t c);

using DecorLengthReader = std::function<std::optional<LengthPercent>(ComponentValue const& value)>;
using DecorColorReader = std::function<bool(ComponentValue const& value, ComputedStyle& style)>;

// One declaration of these properties. Whether `name` is one of them; a
// value it does not take changes nothing. `color` puts a value that is a
// color in text_emphasis_color.
bool apply_text_decor_property(ComputedStyle& style, std::string_view name, std::vector<ComponentValue const*> const& values,
    DecorLengthReader const& length, DecorColorReader const& color);

// The value as CSS writes it, computed or (`specified`) as it was declared;
// nullopt for a name that is not one of these properties.
std::optional<std::string> text_decor_property_text(ComputedStyle const& style, std::string_view name, bool specified,
    std::function<std::string(LengthPercent const&)> const& length_text);

struct TextDecorPropertyCopy {
    std::string_view name;
    bool inherited;
    void (*copy)(ComputedStyle& to, ComputedStyle const& from);
};
std::vector<TextDecorPropertyCopy> const& text_decor_property_copies();

}
