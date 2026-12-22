#pragma once

#include "css/ComputedStyle.h"
#include "css/Parser.h"

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace sashfold::css {

// The six alignment properties of css-align-3 and their three shorthands:
// one reader and one writer of their values, for the cascade and for the
// scripts that read a value back.
enum class AlignmentProperty : std::uint8_t {
    AlignContent,
    JustifyContent,
    AlignItems,
    JustifyItems,
    AlignSelf,
    JustifySelf,
};

std::optional<AlignmentProperty> alignment_property(std::string_view name);

// place-content, place-items and place-self: the block-axis property, then
// the inline-axis one.
std::optional<std::pair<AlignmentProperty, AlignmentProperty>> place_shorthand(std::string_view name);

// A property's value read from its component values, white space left out;
// nothing for what its grammar does not take (§5.1, §5.2, §6.1 to §6.4).
std::optional<AlignmentWord> parse_alignment(AlignmentProperty property, std::span<ComponentValue const* const> values);

// A shorthand's two values; the second, left out, is the first again,
// except that place-content after a baseline takes `start` (§5.3).
std::optional<std::pair<AlignmentWord, AlignmentWord>> parse_place(
    std::pair<AlignmentProperty, AlignmentProperty> shorthand, std::span<ComponentValue const* const> values);

// A value in its shortest form: `first` is never written, and `legacy`
// comes before its direction.
std::string alignment_text(AlignmentWord const& word);

// A shorthand's text from its two values: one of them where both say the same.
std::string place_text(AlignmentWord const& align, AlignmentWord const& justify);

// Writes a value into a style: the words as they are, and the keyword
// folded into what layout reads.
void set_alignment(ComputedStyle& style, AlignmentProperty property, AlignmentWord const& word);
AlignmentWord const& alignment_of(ComputedStyle const& style, AlignmentProperty property);
void copy_alignment(ComputedStyle& to, ComputedStyle const& from, AlignmentProperty property);

// justify-items: legacy (§6.3) computes to the parent's value where that
// carries `legacy`, and to normal where it does not. It is also the
// property's initial value.
void settle_legacy_justify_items(ComputedStyle& style, ComputedStyle const& parent);

}
