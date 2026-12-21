#include "css/AnchorStyle.h"

#include "core/Ascii.h"
#include "css/ComputedStyle.h"

#include <algorithm>

namespace sashfold::css {

namespace {

using Values = std::vector<ComponentValue const*>;

std::optional<std::string> word_of(ComponentValue const* value)
{
    if (!value->is_token(Token::Type::Ident))
        return std::nullopt;
    std::string out;
    for (char const c : value->token().value)
        out += static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    return out;
}

bool dashed(ComponentValue const* value)
{
    return value->is_token(Token::Type::Ident) && value->token().value.starts_with("--") && value->token().value.size() > 2;
}

// A comma-separated list of dashed names; nullopt when it is not one.
std::optional<std::vector<std::string>> dashed_list(Values const& values)
{
    std::vector<std::string> names;
    bool wants = true;
    for (ComponentValue const* value : values) {
        if (value->is_token(Token::Type::Comma)) {
            if (wants)
                return std::nullopt;
            wants = true;
            continue;
        }
        if (!wants || !dashed(value))
            return std::nullopt;
        names.push_back(value->token().value);
        wants = false;
    }
    if (wants)
        return std::nullopt;
    return names;
}

// The families of position-area's keywords: which axis each names.
enum class Family : std::uint8_t { X, Y, Inline, Block, SelfInline, SelfBlock, Generic, SelfGeneric, Center, SpanAll };

std::optional<Family> family_of(std::string const& word)
{
    if (word == "center")
        return Family::Center;
    if (word == "span-all")
        return Family::SpanAll;
    std::string_view rest = word;
    if (rest.starts_with("span-"))
        rest.remove_prefix(5);
    if (rest == "left" || rest == "right" || rest == "x-start" || rest == "x-end" || rest == "self-x-start" || rest == "self-x-end")
        return Family::X;
    if (rest == "top" || rest == "bottom" || rest == "y-start" || rest == "y-end" || rest == "self-y-start" || rest == "self-y-end")
        return Family::Y;
    if (rest == "inline-start" || rest == "inline-end")
        return Family::Inline;
    if (rest == "block-start" || rest == "block-end")
        return Family::Block;
    if (rest == "self-inline-start" || rest == "self-inline-end")
        return Family::SelfInline;
    if (rest == "self-block-start" || rest == "self-block-end")
        return Family::SelfBlock;
    if (rest == "start" || rest == "end")
        return Family::Generic;
    if (rest == "self-start" || rest == "self-end")
        return Family::SelfGeneric;
    return std::nullopt;
}

// The family an axis keyword goes first in a pair: x before y, block
// before inline.
bool major(Family family) { return family == Family::X || family == Family::Block || family == Family::SelfBlock; }

std::optional<Family> partner(Family family)
{
    switch (family) {
    case Family::X: return Family::Y;
    case Family::Y: return Family::X;
    case Family::Block: return Family::Inline;
    case Family::Inline: return Family::Block;
    case Family::SelfBlock: return Family::SelfInline;
    case Family::SelfInline: return Family::SelfBlock;
    default: return std::nullopt;
    }
}

constexpr std::pair<std::string_view, std::uint8_t> tactic_words[] = { { "flip-block", AnchorStyle::flip_block },
    { "flip-inline", AnchorStyle::flip_inline }, { "flip-start", AnchorStyle::flip_start }, { "flip-x", AnchorStyle::flip_x },
    { "flip-y", AnchorStyle::flip_y } };

constexpr std::pair<std::string_view, AnchorStyle::TryOrder> order_words[] = { { "normal", AnchorStyle::TryOrder::Normal },
    { "most-width", AnchorStyle::TryOrder::MostWidth }, { "most-height", AnchorStyle::TryOrder::MostHeight },
    { "most-block-size", AnchorStyle::TryOrder::MostBlockSize }, { "most-inline-size", AnchorStyle::TryOrder::MostInlineSize } };

std::optional<std::vector<AnchorStyle::Fallback>> parse_fallbacks(Values const& values)
{
    if (values.size() == 1 && word_of(values[0]) == "none")
        return std::vector<AnchorStyle::Fallback> {};
    std::vector<AnchorStyle::Fallback> list;
    Values item;
    auto const finish = [&]() -> bool {
        if (item.empty())
            return false;
        AnchorStyle::Fallback fallback;
        if (std::optional<PositionArea> const area = parse_position_area(item); area && !area->none()) {
            fallback.area = *area;
            list.push_back(std::move(fallback));
            item.clear();
            return true;
        }
        for (ComponentValue const* value : item) {
            if (dashed(value)) {
                if (!fallback.name.empty())
                    return false;
                fallback.name = value->token().value;
                continue;
            }
            std::optional<std::string> const word = word_of(value);
            auto const found = word ? std::find_if(std::begin(tactic_words), std::end(tactic_words), [&](auto const& entry) { return entry.first == *word; })
                                    : std::end(tactic_words);
            if (found == std::end(tactic_words) || (fallback.tactics & found->second) != 0)
                return false;
            fallback.tactics |= found->second;
            fallback.order.push_back(found->second);
        }
        list.push_back(std::move(fallback));
        item.clear();
        return true;
    };
    for (ComponentValue const* value : values) {
        if (value->is_token(Token::Type::Comma)) {
            if (!finish())
                return std::nullopt;
            continue;
        }
        item.push_back(value);
    }
    if (!finish())
        return std::nullopt;
    return list;
}

std::string fallbacks_text(std::vector<AnchorStyle::Fallback> const& fallbacks)
{
    if (fallbacks.empty())
        return "none";
    std::string out;
    for (AnchorStyle::Fallback const& fallback : fallbacks) {
        std::string one = fallback.name;
        if (!fallback.area.none()) {
            one = fallback.area.text();
        } else {
            for (std::uint8_t const tactic : fallback.order) {
                for (auto const& [word, bit] : tactic_words) {
                    if (bit == tactic)
                        one += (one.empty() ? "" : " ") + std::string(word);
                }
            }
        }
        out += (out.empty() ? "" : ", ") + one;
    }
    return out;
}

std::string list_text(std::vector<std::string> const& names, char const* none)
{
    if (names.empty())
        return none;
    std::string out;
    for (std::string const& name : names)
        out += (out.empty() ? "" : ", ") + name;
    return out;
}

}

std::optional<PositionArea> parse_position_area(Values const& values)
{
    if (values.empty() || values.size() > 2)
        return std::nullopt;
    std::optional<std::string> const first = word_of(values[0]);
    if (!first)
        return std::nullopt;
    if (*first == "none")
        return values.size() == 1 ? std::optional(PositionArea {}) : std::nullopt;
    std::optional<Family> const a = family_of(*first);
    if (!a)
        return std::nullopt;
    if (values.size() == 1)
        return PositionArea { *first, {} };
    std::optional<std::string> const second = word_of(values[1]);
    std::optional<Family> const b = second ? family_of(*second) : std::nullopt;
    if (!b)
        return std::nullopt;
    bool const a_open = *a == Family::Center || *a == Family::SpanAll;
    bool const b_open = *b == Family::Center || *b == Family::SpanAll;
    if (a_open && b_open)
        return *first == *second ? PositionArea { *first, {} } : PositionArea { *first, *second };
    // A keyword of no one axis, with its own kind or the two open ones:
    // as written, one when the two are the same.
    bool const a_generic = *a == Family::Generic || *a == Family::SelfGeneric;
    bool const b_generic = *b == Family::Generic || *b == Family::SelfGeneric;
    if (a_generic || b_generic) {
        if ((a_generic && b_generic && *a != *b) || (a_generic && !b_generic && !b_open) || (b_generic && !a_generic && !a_open))
            return std::nullopt;
        return *first == *second ? PositionArea { *first, {} } : PositionArea { *first, *second };
    }
    // One axis's keyword and an open one: span-all says nothing; center
    // goes on the other axis's side.
    if (a_open || b_open) {
        std::string const& word = a_open ? *second : *first;
        Family const family = a_open ? *b : *a;
        std::string const& open = a_open ? *first : *second;
        if (open == "span-all")
            return PositionArea { word, {} };
        return major(family) ? PositionArea { word, open } : PositionArea { open, word };
    }
    if (partner(*a) != *b)
        return std::nullopt;
    return major(*a) ? PositionArea { *first, *second } : PositionArea { *second, *first };
}

AnchorStyle const& anchor_style_of(ComputedStyle const& style)
{
    static AnchorStyle const initial;
    return style.anchor ? *style.anchor : initial;
}

void edit_anchor_style(ComputedStyle& style, std::function<void(AnchorStyle&)> const& change)
{
    AnchorStyle next = anchor_style_of(style);
    change(next);
    if (next == AnchorStyle {} && next.tries.empty())
        style.anchor = nullptr;
    else
        style.anchor = std::make_shared<AnchorStyle const>(std::move(next));
}

bool apply_anchor_property(ComputedStyle& style, std::string_view name, Values const& values)
{
    if (values.empty())
        return name == "anchor-name" || name == "anchor-scope" || name == "position-anchor" || name == "position-area"
            || name.starts_with("position-try") || name == "position-visibility";
    std::optional<std::string> const only = values.size() == 1 ? word_of(values[0]) : std::nullopt;
    if (name == "anchor-name") {
        std::optional<std::vector<std::string>> names = only == "none" ? std::optional(std::vector<std::string> {}) : dashed_list(values);
        if (names)
            edit_anchor_style(style, [&](AnchorStyle& s) { s.names = std::move(*names); });
        return true;
    }
    if (name == "anchor-scope") {
        if (only == "none" || only == "all") {
            edit_anchor_style(style, [&](AnchorStyle& s) {
                s.scope = *only == "all" ? AnchorStyle::Scope::All : AnchorStyle::Scope::None;
                s.scope_names.clear();
            });
        } else if (std::optional<std::vector<std::string>> names = dashed_list(values)) {
            edit_anchor_style(style, [&](AnchorStyle& s) {
                s.scope = AnchorStyle::Scope::Names;
                s.scope_names = std::move(*names);
            });
        }
        return true;
    }
    if (name == "position-anchor") {
        if (values.size() != 1)
            return true;
        if (only == "auto" || only == "none" || dashed(values[0])) {
            std::string const value = only == "auto" ? std::string() : values[0]->token().value;
            edit_anchor_style(style, [&](AnchorStyle& s) { s.position_anchor = value; });
        }
        return true;
    }
    if (name == "position-area") {
        if (std::optional<PositionArea> const area = parse_position_area(values))
            edit_anchor_style(style, [&](AnchorStyle& s) { s.area = *area; });
        return true;
    }
    if (name == "position-try-fallbacks") {
        if (std::optional<std::vector<AnchorStyle::Fallback>> list = parse_fallbacks(values))
            edit_anchor_style(style, [&](AnchorStyle& s) { s.fallbacks = std::move(*list); });
        return true;
    }
    if (name == "position-try-order" || name == "position-try") {
        std::optional<AnchorStyle::TryOrder> order;
        std::size_t from = 0;
        if (std::optional<std::string> const word = word_of(values[0])) {
            for (auto const& [text, value] : order_words) {
                if (*word == text)
                    order = value;
            }
        }
        if (name == "position-try-order") {
            if (order && values.size() == 1)
                edit_anchor_style(style, [&](AnchorStyle& s) { s.try_order = *order; });
            return true;
        }
        if (order)
            from = 1;
        Values const rest(values.begin() + static_cast<std::ptrdiff_t>(from), values.end());
        std::optional<std::vector<AnchorStyle::Fallback>> list = rest.empty() ? std::nullopt : parse_fallbacks(rest);
        if (list)
            edit_anchor_style(style, [&](AnchorStyle& s) {
                s.try_order = order.value_or(AnchorStyle::TryOrder::Normal);
                s.fallbacks = std::move(*list);
            });
        return true;
    }
    if (name == "position-visibility") {
        if (only == "always") {
            edit_anchor_style(style, [](AnchorStyle& s) { s.visibility = 0; });
            return true;
        }
        std::uint8_t bits = 0;
        for (ComponentValue const* value : values) {
            std::optional<std::string> const word = word_of(value);
            std::uint8_t const bit = word == "anchors-valid" ? AnchorStyle::anchors_valid
                : word == "anchors-visible"                ? AnchorStyle::anchors_visible
                : word == "no-overflow"                    ? AnchorStyle::no_overflow
                                                           : 0;
            if (bit == 0 || (bits & bit) != 0)
                return true;
            bits |= bit;
        }
        edit_anchor_style(style, [&](AnchorStyle& s) { s.visibility = bits; });
        return true;
    }
    return false;
}

std::optional<std::string> anchor_property_text(ComputedStyle const& style, std::string_view name, bool computed)
{
    AnchorStyle const& s = anchor_style_of(style);
    if (name == "anchor-name")
        return list_text(s.names, "none");
    if (name == "anchor-scope")
        return s.scope == AnchorStyle::Scope::All ? "all" : list_text(s.scope_names, "none");
    if (name == "position-anchor")
        return s.position_anchor.empty() ? "auto" : s.position_anchor;
    if (name == "position-area") {
        // Computed, a block keyword and an inline one are the start/end pair
        // they come to (§3.1): block-start inline-end is start end.
        if (computed && !s.area.second.empty()) {
            std::optional<Family> const a = family_of(s.area.first);
            std::optional<Family> const b = family_of(s.area.second);
            // start/end beside span-all: the block axis's when first, the
            // inline axis's when second, and span-all says nothing.
            auto const on_axis = [](std::string word, std::string_view axis) {
                std::size_t const at = word.ends_with("start") ? word.size() - 5 : word.size() - 3;
                return word.insert(at, axis);
            };
            if ((a == Family::Generic || a == Family::SelfGeneric) && b == Family::SpanAll)
                return on_axis(s.area.first, "block-");
            if (a == Family::SpanAll && (b == Family::Generic || b == Family::SelfGeneric))
                return on_axis(s.area.second, "inline-");
            bool const own = a == Family::SelfBlock && b == Family::SelfInline;
            bool const block_center = (a == Family::Block || a == Family::SelfBlock) && s.area.second == "center";
            bool const center_inline = s.area.first == "center" && (b == Family::Inline || b == Family::SelfInline);
            if ((a == Family::Block && b == Family::Inline) || own || block_center || center_inline) {
                auto const plain = [own](std::string word) {
                    for (std::string_view const axis : { "block-", "inline-" }) {
                        std::size_t const at = word.find(axis);
                        if (at != std::string::npos)
                            word.erase(at, axis.size());
                    }
                    static_cast<void>(own);
                    return word;
                };
                std::string const first = plain(s.area.first);
                std::string const second = plain(s.area.second);
                return first == second ? first : first + " " + second;
            }
        }
        return s.area.text();
    }
    if (name == "position-try-fallbacks")
        return fallbacks_text(s.fallbacks);
    std::string order;
    for (auto const& [text, value] : order_words) {
        if (value == s.try_order)
            order = text;
    }
    if (name == "position-try-order")
        return order;
    if (name == "position-try")
        return (s.try_order == AnchorStyle::TryOrder::Normal ? "" : order + " ") + fallbacks_text(s.fallbacks);
    if (name == "position-visibility") {
        if (s.visibility == 0)
            return "always";
        std::string out;
        for (auto const& [bit, word] : { std::pair { AnchorStyle::anchors_valid, "anchors-valid" }, std::pair { AnchorStyle::anchors_visible, "anchors-visible" },
                 std::pair { AnchorStyle::no_overflow, "no-overflow" } }) {
            if ((s.visibility & bit) != 0)
                out += (out.empty() ? "" : " ") + std::string(word);
        }
        return out;
    }
    return std::nullopt;
}

std::vector<AnchorPropertyCopy> const& anchor_property_copies()
{
    using S = ComputedStyle;
    static std::vector<AnchorPropertyCopy> const table = {
        { "anchor-name", false, [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) { s.names = anchor_style_of(from).names; }); } },
        { "anchor-scope", false,
            [](S& to, S const& from) {
                edit_anchor_style(to, [&](AnchorStyle& s) {
                    s.scope = anchor_style_of(from).scope;
                    s.scope_names = anchor_style_of(from).scope_names;
                });
            } },
        { "position-anchor", false,
            [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) { s.position_anchor = anchor_style_of(from).position_anchor; }); } },
        { "position-area", false, [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) { s.area = anchor_style_of(from).area; }); } },
        { "position-try-fallbacks", false,
            [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) { s.fallbacks = anchor_style_of(from).fallbacks; }); } },
        { "position-try-order", false,
            [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) { s.try_order = anchor_style_of(from).try_order; }); } },
        { "position-try", false,
            [](S& to, S const& from) {
                edit_anchor_style(to, [&](AnchorStyle& s) {
                    s.try_order = anchor_style_of(from).try_order;
                    s.fallbacks = anchor_style_of(from).fallbacks;
                });
            } },
        { "position-visibility", false,
            [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) { s.visibility = anchor_style_of(from).visibility; }); } },
    };
    return table;
}

bool position_try_property(std::string_view name)
{
    static constexpr std::string_view allowed[] = { "top", "right", "bottom", "left", "inset", "inset-block", "inset-inline",
        "inset-block-start", "inset-block-end", "inset-inline-start", "inset-inline-end", "margin", "margin-top", "margin-right",
        "margin-bottom", "margin-left", "margin-block", "margin-inline", "margin-block-start", "margin-block-end", "margin-inline-start",
        "margin-inline-end", "width", "height", "min-width", "min-height", "max-width", "max-height", "block-size", "inline-size",
        "min-block-size", "min-inline-size", "max-block-size", "max-inline-size", "align-self", "justify-self", "place-self",
        "position-anchor", "position-area" };
    return std::find(std::begin(allowed), std::end(allowed), name) != std::end(allowed);
}

}
