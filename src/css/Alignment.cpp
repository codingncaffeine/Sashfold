#include "css/Alignment.h"

#include "core/Ascii.h"

namespace sashfold::css {

namespace {

using K = AlignmentKeyword;
using P = AlignmentProperty;

bool is_content(P property) { return property == P::AlignContent || property == P::JustifyContent; }
bool is_self(P property) { return property == P::AlignSelf || property == P::JustifySelf; }
bool is_inline_axis(P property)
{
    return property == P::JustifyContent || property == P::JustifyItems || property == P::JustifySelf;
}

std::optional<K> keyword_of(std::string_view text)
{
    for (std::size_t i = 0; i < std::size(alignment_keywords); ++i) {
        if (ascii_ci_equals(text, alignment_keywords[i]))
            return static_cast<K>(i);
    }
    return std::nullopt;
}

// <content-position>, or <self-position> for the properties of items; and
// left and right, which name the ends of the inline axis alone.
bool is_position(P property, K keyword)
{
    switch (keyword) {
    case K::Center:
    case K::Start:
    case K::End:
    case K::FlexStart:
    case K::FlexEnd:
        return true;
    case K::SelfStart:
    case K::SelfEnd:
        return !is_content(property);
    case K::AnchorCenter: // a position of the self properties alone (css-anchor-position-1 §5.1)
        return is_self(property);
    case K::Left:
    case K::Right:
        return is_inline_axis(property);
    default:
        return false;
    }
}

JustifyContent fold_justify_content(K keyword)
{
    switch (keyword) {
    case K::Stretch:
        return JustifyContent::Stretch;
    case K::FlexStart:
    case K::Start:
    case K::Left:
        return JustifyContent::FlexStart;
    case K::FlexEnd:
    case K::End:
    case K::Right:
        return JustifyContent::FlexEnd;
    case K::Center:
        return JustifyContent::Center;
    case K::SpaceBetween:
        return JustifyContent::SpaceBetween;
    case K::SpaceAround:
        return JustifyContent::SpaceAround;
    case K::SpaceEvenly:
        return JustifyContent::SpaceEvenly;
    default:
        return JustifyContent::Normal;
    }
}

// A baseline that no one shares falls back to the start, the last one to
// the end (§4.2).
AlignContent fold_align_content(AlignmentWord const& word)
{
    switch (word.keyword) {
    case K::FlexStart:
    case K::Start:
        return AlignContent::FlexStart;
    case K::FlexEnd:
    case K::End:
        return AlignContent::FlexEnd;
    case K::Baseline:
        return word.last ? AlignContent::FlexEnd : AlignContent::FlexStart;
    case K::Center:
        return AlignContent::Center;
    case K::SpaceBetween:
        return AlignContent::SpaceBetween;
    case K::SpaceAround:
        return AlignContent::SpaceAround;
    case K::SpaceEvenly:
        return AlignContent::SpaceEvenly;
    default:
        return AlignContent::Stretch;
    }
}

AlignItems fold_items(K keyword)
{
    switch (keyword) {
    case K::Auto:
        return AlignItems::Auto;
    case K::Stretch:
        return AlignItems::Stretch;
    case K::FlexStart:
    case K::Start:
    case K::SelfStart:
    case K::Left:
        return AlignItems::FlexStart;
    case K::FlexEnd:
    case K::End:
    case K::SelfEnd:
    case K::Right:
        return AlignItems::FlexEnd;
    case K::Center:
    case K::AnchorCenter: // centered over the anchor where there is one; else centered
        return AlignItems::Center;
    case K::Baseline:
        return AlignItems::Baseline;
    default:
        return AlignItems::Normal;
    }
}

}

std::optional<AlignmentProperty> alignment_property(std::string_view name)
{
    static constexpr std::pair<std::string_view, P> names[] = { { "align-content", P::AlignContent },
        { "justify-content", P::JustifyContent }, { "align-items", P::AlignItems }, { "justify-items", P::JustifyItems },
        { "align-self", P::AlignSelf }, { "justify-self", P::JustifySelf } };
    for (auto const& [text, property] : names) {
        if (text == name)
            return property;
    }
    return std::nullopt;
}

std::optional<std::pair<AlignmentProperty, AlignmentProperty>> place_shorthand(std::string_view name)
{
    if (name == "place-content")
        return std::pair { P::AlignContent, P::JustifyContent };
    if (name == "place-items")
        return std::pair { P::AlignItems, P::JustifyItems };
    if (name == "place-self")
        return std::pair { P::AlignSelf, P::JustifySelf };
    return std::nullopt;
}

std::optional<AlignmentWord> parse_alignment(AlignmentProperty property, std::span<ComponentValue const* const> values)
{
    if (values.empty() || values.size() > 2)
        return std::nullopt;
    for (ComponentValue const* const value : values) {
        if (!value->is_token(Token::Type::Ident))
            return std::nullopt;
    }
    if (values.size() == 1) {
        std::optional<K> const keyword = keyword_of(values[0]->token().value);
        if (!keyword)
            return std::nullopt;
        AlignmentWord word { *keyword };
        switch (*keyword) {
        case K::Normal:
            return word;
        case K::Auto:
            return is_self(property) ? std::optional(word) : std::nullopt;
        case K::Stretch:
            return word;
        case K::Baseline:
            return property != P::JustifyContent ? std::optional(word) : std::nullopt;
        case K::SpaceBetween:
        case K::SpaceAround:
        case K::SpaceEvenly:
            return is_content(property) ? std::optional(word) : std::nullopt;
        case K::Legacy:
            word.legacy = true;
            return property == P::JustifyItems ? std::optional(word) : std::nullopt;
        default:
            return is_position(property, *keyword) ? std::optional(word) : std::nullopt;
        }
    }
    std::string_view const first = values[0]->token().value;
    std::string_view const second = values[1]->token().value;
    // legacy with left, right or center, in either order (§6.3).
    if (property == P::JustifyItems && (ascii_ci_equals(first, "legacy") || ascii_ci_equals(second, "legacy"))) {
        std::optional<K> const keyword = keyword_of(ascii_ci_equals(first, "legacy") ? second : first);
        if (!keyword || (*keyword != K::Left && *keyword != K::Right && *keyword != K::Center))
            return std::nullopt;
        AlignmentWord word { *keyword };
        word.legacy = true;
        return word;
    }
    std::optional<K> const keyword = keyword_of(second);
    if (!keyword)
        return std::nullopt;
    AlignmentWord word { *keyword };
    // first and last go before baseline alone (§4.2), safe and unsafe
    // before a position alone (§4.4).
    if (*keyword == K::Baseline && property != P::JustifyContent) {
        if (ascii_ci_equals(first, "last"))
            word.last = true;
        else if (!ascii_ci_equals(first, "first"))
            return std::nullopt;
        return word;
    }
    if (!is_position(property, *keyword))
        return std::nullopt;
    if (ascii_ci_equals(first, "safe"))
        word.safe = true;
    else if (ascii_ci_equals(first, "unsafe"))
        word.unsafe = true;
    else
        return std::nullopt;
    return word;
}

std::optional<std::pair<AlignmentWord, AlignmentWord>> parse_place(
    std::pair<AlignmentProperty, AlignmentProperty> shorthand, std::span<ComponentValue const* const> values)
{
    for (std::size_t split = 1; split <= 2 && split <= values.size(); ++split) {
        std::optional<AlignmentWord> const align = parse_alignment(shorthand.first, values.first(split));
        if (!align)
            continue;
        if (split == values.size()) {
            if (shorthand.first == P::AlignContent && align->keyword == K::Baseline)
                return std::pair { *align, AlignmentWord { K::Start } };
            return std::pair { *align, *align };
        }
        if (std::optional<AlignmentWord> const justify = parse_alignment(shorthand.second, values.subspan(split)))
            return std::pair { *align, *justify };
    }
    return std::nullopt;
}

std::string alignment_text(AlignmentWord const& word)
{
    std::string const keyword = alignment_keywords[static_cast<std::size_t>(word.keyword)];
    if (word.keyword == K::Legacy)
        return keyword;
    if (word.legacy)
        return "legacy " + keyword;
    if (word.keyword == K::Baseline)
        return word.last ? "last " + keyword : keyword;
    if (word.safe)
        return "safe " + keyword;
    if (word.unsafe)
        return "unsafe " + keyword;
    return keyword;
}

std::string place_text(AlignmentWord const& align, AlignmentWord const& justify)
{
    std::string const first = alignment_text(align);
    std::string const second = alignment_text(justify);
    return first == second ? first : first + " " + second;
}

void set_alignment(ComputedStyle& style, AlignmentProperty property, AlignmentWord const& word)
{
    switch (property) {
    case P::AlignContent:
        style.align_content_word = word;
        style.align_content = fold_align_content(word);
        break;
    case P::JustifyContent:
        style.justify_content_word = word;
        style.justify_content = fold_justify_content(word.keyword);
        break;
    case P::AlignItems:
        style.align_items_word = word;
        style.align_items = fold_items(word.keyword);
        break;
    case P::JustifyItems:
        style.justify_items_word = word;
        style.justify_items = fold_items(word.keyword);
        break;
    case P::AlignSelf:
        style.align_self_word = word;
        style.align_self = fold_items(word.keyword);
        break;
    case P::JustifySelf:
        style.justify_self_word = word;
        style.justify_self = fold_items(word.keyword);
        break;
    }
}

AlignmentWord const& alignment_of(ComputedStyle const& style, AlignmentProperty property)
{
    switch (property) {
    case P::AlignContent:
        return style.align_content_word;
    case P::JustifyContent:
        return style.justify_content_word;
    case P::AlignItems:
        return style.align_items_word;
    case P::JustifyItems:
        return style.justify_items_word;
    case P::AlignSelf:
        return style.align_self_word;
    case P::JustifySelf:
        break;
    }
    return style.justify_self_word;
}

void copy_alignment(ComputedStyle& to, ComputedStyle const& from, AlignmentProperty property)
{
    set_alignment(to, property, alignment_of(from, property));
}

void settle_legacy_justify_items(ComputedStyle& style, ComputedStyle const& parent)
{
    if (style.justify_items_word.keyword != K::Legacy)
        return;
    bool const handed_on = parent.justify_items_word.legacy && parent.justify_items_word.keyword != K::Legacy;
    set_alignment(style, P::JustifyItems, handed_on ? parent.justify_items_word : AlignmentWord {});
}

}
