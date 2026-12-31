#include "css/AnchorStyle.h"

#include "core/Ascii.h"
#include "css/ComputedStyle.h"
#include "css/LengthMath.h"
#include "css/StyleResolver.h"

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
        for (std::size_t i = 0; i < item.size(); ++i) {
            ComponentValue const* const value = item[i];
            if (dashed(value)) {
                // A rule's name goes before its tactics or after them all.
                if (!fallback.name.empty() || (i != 0 && i + 1 != item.size()))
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

namespace {

// The side of the page — 0 top, 1 right, 2 bottom, 3 left — where a
// writing mode's block axis starts, and its inline axis.
int block_start_side(WritingMode mode) { return !is_vertical(mode) ? 0 : blocks_run_left(mode) ? 1 : 3; }
int inline_start_side(WritingMode mode, bool rtl)
{
    if (!is_vertical(mode))
        return rtl ? 1 : 3;
    return inline_runs_up(mode) != rtl ? 2 : 0;
}

bool same_style(std::shared_ptr<ComputedStyle const> const& a, std::shared_ptr<ComputedStyle const> const& b)
{
    return a == b || (a && b && !first_style_difference(*a, *b));
}

using LengthField = LengthPercent ComputedStyle::*;
// The properties an anchor function may be in, in AnchorSettled's order.
constexpr LengthField anchor_fields[14] = { &ComputedStyle::top, &ComputedStyle::right, &ComputedStyle::bottom, &ComputedStyle::left,
    &ComputedStyle::width, &ComputedStyle::height, &ComputedStyle::min_width, &ComputedStyle::max_width, &ComputedStyle::min_height,
    &ComputedStyle::max_height, &ComputedStyle::margin_top, &ComputedStyle::margin_right, &ComputedStyle::margin_bottom,
    &ComputedStyle::margin_left };

// Where a position area's word puts the box on the page: which axis (0
// across, 1 down) and which part of it.
struct PlacedWord {
    enum class Part : std::uint8_t { Any, Center, All, Low, High, SpanLow, SpanHigh };
    int axis = -1; // -1 for a word of either
    Part part = Part::Any;
};

PlacedWord place_word(std::string_view word, int slot, WritingMode cb_mode, bool cb_rtl, WritingMode own_mode, bool own_rtl)
{
    using Part = PlacedWord::Part;
    if (word == "any")
        return {};
    if (word == "center")
        return { -1, Part::Center };
    if (word == "span-all")
        return { -1, Part::All };
    bool const span = word.starts_with("span-");
    if (span)
        word.remove_prefix(5);
    auto const placed = [&](int side) {
        bool const high = side == 1 || side == 2;
        return PlacedWord { side == 1 || side == 3 ? 0 : 1, span ? (high ? Part::SpanHigh : Part::SpanLow) : high ? Part::High : Part::Low };
    };
    static constexpr std::string_view sides[4] = { "top", "right", "bottom", "left" };
    for (int side = 0; side < 4; ++side) {
        if (word == sides[side])
            return placed(side);
    }
    bool const self = word.starts_with("self-");
    if (self)
        word.remove_prefix(5);
    WritingMode const mode = self ? own_mode : cb_mode;
    int const block = block_start_side(mode);
    int const inline_side = inline_start_side(mode, self ? own_rtl : cb_rtl);
    bool const block_is_down = block == 0 || block == 2;
    int start = block;
    if (word.starts_with("x-"))
        start = block_is_down ? inline_side : block;
    else if (word.starts_with("y-"))
        start = block_is_down ? block : inline_side;
    else if (word.starts_with("inline-") || (!word.starts_with("block-") && slot == 1))
        start = inline_side;
    return placed(word.ends_with("end") ? (start + 2) % 4 : start);
}

// The two parts, across and down, a position area names; a word left out is
// `rest`, but for a word that is said of both axes.
std::pair<PlacedWord::Part, PlacedWord::Part> placed_area(PositionArea const& area, PlacedWord::Part rest, WritingMode cb_mode,
    bool cb_rtl, WritingMode own_mode, bool own_rtl)
{
    std::string_view second = area.second;
    if (second.empty()) {
        std::string_view word = area.first;
        if (word.starts_with("span-") && word != "span-all")
            word.remove_prefix(5);
        if (word == "center" || word == "span-all" || word == "any" || word == "start" || word == "end" || word == "self-start" || word == "self-end")
            second = area.first;
    }
    PlacedWord a = place_word(area.first, 0, cb_mode, cb_rtl, own_mode, own_rtl);
    PlacedWord b = second.empty() ? PlacedWord { -1, rest } : place_word(second, 1, cb_mode, cb_rtl, own_mode, own_rtl);
    // Two words of no axis are the block one, then the inline one.
    if (a.axis < 0 && b.axis < 0)
        a.axis = is_vertical(cb_mode) ? 0 : 1;
    if (a.axis < 0)
        a.axis = 1 - b.axis;
    return a.axis == 0 ? std::pair { a.part, b.part } : std::pair { b.part, a.part };
}

}

bool AnchorStyle::operator==(AnchorStyle const& other) const
{
    return says_the_same(other) && tries.size() == other.tries.size()
        && std::equal(tries.begin(), tries.end(), other.tries.begin(), same_style) && same_style(base, other.base);
}

bool style_reads_anchor(ComputedStyle const& style)
{
    return std::any_of(std::begin(anchor_fields), std::end(anchor_fields), [&](LengthField field) {
        LengthPercent const& length = style.*field;
        return length.kind == LengthPercent::Kind::Math && expression_reads_anchor(length.expression);
    });
}

void write_settled(ComputedStyle& style, AnchorSettled const& settled)
{
    for (int i = 0; i < 14; ++i) {
        LengthPercent& length = style.*anchor_fields[i];
        if (length.kind != LengthPercent::Kind::Math || !expression_reads_anchor(length.expression) || (settled.asked & (1u << i)) == 0)
            continue;
        // (A minimum or a maximum that is its fallback's keeps a percentage
        // one: the used value is no more what it computes to than without.)
        if (i >= 6 && i < 10 && ((settled.failed | settled.answered) & (1u << i)) == 0) {
            std::uint32_t const left = expression_without_queries(length.expression);
            std::optional<std::pair<float, float>> const plain = plain_expression(left);
            length = plain ? LengthPercent::calc(plain->first, plain->second) : LengthPercent::math(left);
        } else if ((settled.failed & (1u << i)) == 0)
            length = LengthPercent::px(settled.px[i]);
        else
            length = i >= 10 ? LengthPercent::px(0) : LengthPercent::auto_value();
    }
}

std::shared_ptr<ComputedStyle const> position_option_style(ComputedStyle const& from, ComputedStyle const& own,
    AnchorStyle::Fallback const& fallback, WritingMode cb_mode, bool cb_rtl)
{
    auto made = std::make_shared<ComputedStyle>(from);
    // The rule may name another anchor or area; the rest of what the
    // box says of anchors is its own.
    PositionArea const rule_area = anchor_style_of(from).area;
    std::string const rule_anchor = anchor_style_of(from).position_anchor;
    dom::Node const* const rule_tree = anchor_style_of(from).position_anchor_tree;
    made->anchor = own.anchor;
    edit_anchor_style(*made, [&](AnchorStyle& s) {
        s.area = rule_area;
        s.position_anchor = rule_anchor;
        s.position_anchor_tree = rule_tree;
    });
    if (!fallback.area.none()) {
        edit_anchor_style(*made, [&](AnchorStyle& s) { s.area = fallback.area; });
        return made;
    }
    bool const vertical = is_vertical(cb_mode);
    using Side = AnchorQuery::Side;
    auto const flip_length = [](LengthPercent length, std::function<AnchorQuery(AnchorQuery)> const& change) {
        if (length.kind == LengthPercent::Kind::Math)
            length.expression = expression_with_queries(length.expression, change);
        return length;
    };
    // Which axis of the page a word of a position area names — 1 its x,
    // 2 its y, 0 either — as the word stands in its slot of the pair.
    WritingMode const own_mode = own.writing_mode;
    auto const word_axis = [&](std::string_view w, int slot) {
        if (w.starts_with("span-"))
            w.remove_prefix(5);
        if (w == "center" || w == "all")
            return 0;
        if (w == "left" || w == "right")
            return 1;
        if (w == "top" || w == "bottom")
            return 2;
        bool const self = w.starts_with("self-");
        if (self)
            w.remove_prefix(5);
        WritingMode const mode = self ? own_mode : cb_mode;
        if (w.starts_with("x-"))
            return 1;
        if (w.starts_with("y-"))
            return 2;
        bool const block = w.starts_with("block-") || (!w.starts_with("inline-") && slot == 0);
        return is_vertical(mode) == block ? 1 : 2;
    };
    auto const swap_in = [](std::string& word, char const* a, char const* b) {
        std::size_t at = word.find(a);
        if (at != std::string::npos) {
            word.replace(at, std::string_view(a).size(), b);
            return true;
        }
        at = word.find(b);
        if (at != std::string::npos) {
            word.replace(at, std::string_view(b).size(), a);
            return true;
        }
        return false;
    };
    for (std::uint8_t const tactic : fallback.order) {
        bool const swap_y = tactic == AnchorStyle::flip_y || (tactic == AnchorStyle::flip_block && !vertical)
            || (tactic == AnchorStyle::flip_inline && vertical);
        bool const swap_x = tactic == AnchorStyle::flip_x || (tactic == AnchorStyle::flip_inline && !vertical)
            || (tactic == AnchorStyle::flip_block && vertical);
        if (swap_y || swap_x) {
            auto const change = [swap_x, swap_y](AnchorQuery query) {
                if (swap_y && query.side == Side::Top)
                    query.side = Side::Bottom;
                else if (swap_y && query.side == Side::Bottom)
                    query.side = Side::Top;
                if (swap_x && query.side == Side::Left)
                    query.side = Side::Right;
                else if (swap_x && query.side == Side::Right)
                    query.side = Side::Left;
                if (query.side == Side::Start)
                    query.side = Side::End;
                else if (query.side == Side::End)
                    query.side = Side::Start;
                else if (query.side == Side::SelfStart)
                    query.side = Side::SelfEnd;
                else if (query.side == Side::SelfEnd)
                    query.side = Side::SelfStart;
                else if (query.side == Side::Percent)
                    query.percent = 100 - query.percent;
                return query;
            };
            if (swap_y) {
                std::swap(made->top, made->bottom);
                std::swap(made->margin_top, made->margin_bottom);
                made->top = flip_length(made->top, change);
                made->bottom = flip_length(made->bottom, change);
            }
            if (swap_x) {
                std::swap(made->left, made->right);
                std::swap(made->margin_left, made->margin_right);
                made->left = flip_length(made->left, change);
                made->right = flip_length(made->right, change);
            }
            auto const flip_place = [](AlignmentKeyword& word, AlignItems& items) {
                if (word == AlignmentKeyword::Start || word == AlignmentKeyword::SelfStart || word == AlignmentKeyword::FlexStart
                    || word == AlignmentKeyword::Left) {
                    word = AlignmentKeyword::End;
                    items = AlignItems::FlexEnd;
                } else if (word == AlignmentKeyword::End || word == AlignmentKeyword::SelfEnd || word == AlignmentKeyword::FlexEnd
                    || word == AlignmentKeyword::Right) {
                    word = AlignmentKeyword::Start;
                    items = AlignItems::FlexStart;
                }
            };
            // align-self runs along the box's block axis, justify-self
            // along its inline one.
            bool const align_is_y = !is_vertical(own_mode);
            if (swap_y)
                align_is_y ? flip_place(made->align_self_word.keyword, made->align_self) : flip_place(made->justify_self_word.keyword, made->justify_self);
            if (swap_x)
                align_is_y ? flip_place(made->justify_self_word.keyword, made->justify_self) : flip_place(made->align_self_word.keyword, made->align_self);
            // The area too: each word that names a flipped axis.
            PositionArea area = anchor_style_of(*made).area;
            if (!area.none()) {
                bool const pair = !area.second.empty();
                int axes[2] = { word_axis(area.first, 0), pair ? word_axis(area.second, 1) : 0 };
                if (pair && axes[0] == 0 && axes[1] != 0)
                    axes[0] = 3 - axes[1];
                if (pair && axes[1] == 0 && axes[0] != 0)
                    axes[1] = 3 - axes[0];
                auto const flip_word = [&](std::string& word, int axis) {
                    bool const flipped = (axis == 1 && swap_x) || (axis == 2 && swap_y);
                    if (!flipped)
                        return;
                    if (!swap_in(word, "top", "bottom") && !swap_in(word, "left", "right"))
                        swap_in(word, "start", "end");
                };
                std::string_view const first = area.first;
                bool const bare_single = !pair && axes[0] != 0 && first.find("x-") == std::string_view::npos && first.find("y-") == std::string_view::npos
                    && first.find("block") == std::string_view::npos && first.find("inline") == std::string_view::npos
                    && first.find("top") == std::string_view::npos && first.find("bottom") == std::string_view::npos
                    && first.find("left") == std::string_view::npos && first.find("right") == std::string_view::npos;
                if (bare_single) {
                    // A bare start or end alone is both axes: written out as the pair, one of them flipped.
                    area.second = area.first;
                    flip_word(area.first, word_axis(area.first, 0));
                    flip_word(area.second, word_axis(area.second, 1));
                    if (area.first == area.second)
                        area.second.clear();
                } else {
                    flip_word(area.first, axes[0]);
                    if (pair)
                        flip_word(area.second, axes[1]);
                }
                edit_anchor_style(*made, [&](AnchorStyle& s) { s.area = area; });
            }
        }
        if (tactic == AnchorStyle::flip_start) {
            // The block-start side changes places with the inline-start
            // one, and the two ends likewise: the sides by number, 0 top,
            // 1 right, 2 bottom, 3 left.
            int const block = block_start_side(cb_mode);
            int const inline_side = inline_start_side(cb_mode, cb_rtl);
            int to[4];
            to[block] = inline_side;
            to[inline_side] = block;
            to[(block + 2) % 4] = (inline_side + 2) % 4;
            to[(inline_side + 2) % 4] = (block + 2) % 4;
            LengthPercent ComputedStyle::* const insets[4] = { &ComputedStyle::top, &ComputedStyle::right, &ComputedStyle::bottom, &ComputedStyle::left };
            LengthPercent ComputedStyle::* const margins[4] = { &ComputedStyle::margin_top, &ComputedStyle::margin_right,
                &ComputedStyle::margin_bottom, &ComputedStyle::margin_left };
            ComputedStyle const before = *made;
            for (int side = 0; side < 4; ++side) {
                (*made).*insets[to[side]] = before.*insets[side];
                (*made).*margins[to[side]] = before.*margins[side];
            }
            std::swap(made->width, made->height);
            std::swap(made->min_width, made->min_height);
            std::swap(made->max_width, made->max_height);
            // left and right are the inline axis's own: on their way to
            // the block axis they are the start or the end they name.
            if (AlignmentKeyword& word = made->justify_self_word.keyword;
                word == AlignmentKeyword::Left || word == AlignmentKeyword::Right) {
                bool const at_end = (word == AlignmentKeyword::Right) != cb_rtl;
                word = at_end ? AlignmentKeyword::End : AlignmentKeyword::Start;
                made->justify_self = at_end ? AlignItems::FlexEnd : AlignItems::FlexStart;
            }
            std::swap(made->align_self, made->justify_self);
            std::swap(made->align_self_word, made->justify_self_word);
            auto const change = [&to](AnchorQuery query) {
                static constexpr Side sides[4] = { Side::Top, Side::Right, Side::Bottom, Side::Left };
                for (int side = 0; side < 4; ++side) {
                    if (query.side == sides[side]) {
                        query.side = sides[to[side]];
                        break;
                    }
                }
                using Size = AnchorQuery::Size;
                if (query.size == Size::Width)
                    query.size = Size::Height;
                else if (query.size == Size::Height)
                    query.size = Size::Width;
                return query;
            };
            for (LengthPercent* length : { &made->top, &made->left, &made->bottom, &made->right, &made->width, &made->height })
                *length = flip_length(*length, change);
            // The area's two words name the other axis each.
            PositionArea area = anchor_style_of(*made).area;
            if (!area.none()) {
                static constexpr char const* names[4] = { "top", "right", "bottom", "left" };
                auto const turn_word = [&](std::string& word) {
                    for (int side = 0; side < 4; ++side) {
                        std::size_t const at = word.find(names[side]);
                        if (at != std::string::npos) {
                            word.replace(at, std::string_view(names[side]).size(), names[to[side]]);
                            return;
                        }
                    }
                    if (!swap_in(word, "x-", "y-"))
                        swap_in(word, "block", "inline");
                };
                turn_word(area.first);
                if (!area.second.empty()) {
                    turn_word(area.second);
                    std::swap(area.first, area.second);
                }
                edit_anchor_style(*made, [&](AnchorStyle& s) { s.area = area; });
            }
        }
    }
    return made;
}

std::optional<FallbackQuery> parse_fallback_query(Values const& values)
{
    FallbackQuery query;
    if (values.size() == 1 && word_of(values[0]) == "none") {
        query.none = true;
        return query;
    }
    // A position area with `any` for a word of it.
    std::vector<std::optional<std::string>> words;
    for (ComponentValue const* value : values)
        words.push_back(word_of(value));
    if (!values.empty() && values.size() <= 2 && std::find(words.begin(), words.end(), "any") != words.end()) {
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (words[i] == "any")
                continue;
            std::optional<PositionArea> const other = parse_position_area({ values[i] });
            if (!other || other->none())
                return std::nullopt;
        }
        query.fallback.area = { *words[0], words.size() > 1 ? *words[1] : std::string() };
        if (words.size() == 2 && words[0] == words[1])
            query.fallback.area.second.clear();
        return query;
    }
    if (values.empty() || std::any_of(values.begin(), values.end(), [](ComponentValue const* value) { return value->is_token(Token::Type::Comma); }))
        return std::nullopt;
    std::optional<std::vector<AnchorStyle::Fallback>> const list = parse_fallbacks(values);
    if (!list || list->size() != 1)
        return std::nullopt;
    query.fallback = list->front();
    return query;
}

std::string fallback_query_text(FallbackQuery const& query)
{
    return query.none ? "none" : fallbacks_text({ query.fallback });
}

bool fallback_answers(FallbackQuery const& query, AnchorStyle::Fallback const* applied, WritingMode cb_mode, bool cb_rtl,
    WritingMode own_mode, bool own_rtl)
{
    if (query.none || !applied)
        return query.none && !applied;
    if (query.fallback.area.none() || applied->area.none())
        return query.fallback == *applied;
    using Part = PlacedWord::Part;
    auto const asked = placed_area(query.fallback.area, Part::Any, cb_mode, cb_rtl, own_mode, own_rtl);
    auto const have = placed_area(applied->area, Part::All, cb_mode, cb_rtl, own_mode, own_rtl);
    return (asked.first == Part::Any || asked.first == have.first) && (asked.second == Part::Any || asked.second == have.second);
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
    if (next == AnchorStyle {})
        style.anchor = nullptr;
    else
        style.anchor = std::make_shared<AnchorStyle const>(std::move(next));
}

bool apply_anchor_property(ComputedStyle& style, std::string_view name, Values const& values, dom::Node const* tree)
{
    if (values.empty())
        return name == "anchor-name" || name == "anchor-scope" || name == "position-anchor" || name == "position-area"
            || name.starts_with("position-try") || name == "position-visibility";
    std::optional<std::string> const only = values.size() == 1 ? word_of(values[0]) : std::nullopt;
    if (name == "anchor-name") {
        std::optional<std::vector<std::string>> names = only == "none" ? std::optional(std::vector<std::string> {}) : dashed_list(values);
        if (names)
            edit_anchor_style(style, [&](AnchorStyle& s) {
                s.names = std::move(*names);
                s.names_tree = s.names.empty() ? nullptr : tree;
            });
        return true;
    }
    if (name == "anchor-scope") {
        if (only == "none" || only == "all") {
            edit_anchor_style(style, [&](AnchorStyle& s) {
                s.scope = *only == "all" ? AnchorStyle::Scope::All : AnchorStyle::Scope::None;
                s.scope_names.clear();
                s.scope_tree = *only == "all" ? tree : nullptr;
            });
        } else if (std::optional<std::vector<std::string>> names = dashed_list(values)) {
            edit_anchor_style(style, [&](AnchorStyle& s) {
                s.scope = AnchorStyle::Scope::Names;
                s.scope_names = std::move(*names);
                s.scope_tree = tree;
            });
        }
        return true;
    }
    if (name == "position-anchor") {
        if (values.size() != 1)
            return true;
        bool const named = dashed(values[0]);
        if (only == "normal" || only == "auto" || only == "none" || only == "match-parent" || named) {
            std::string const value = named ? values[0]->token().value : *only == "normal" ? std::string() : *only;
            edit_anchor_style(style, [&](AnchorStyle& s) {
                s.position_anchor = value;
                s.position_anchor_tree = named ? tree : nullptr;
            });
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
            edit_anchor_style(style, [&](AnchorStyle& s) {
                s.fallbacks = std::move(*list);
                s.fallbacks_tree = s.fallbacks.empty() ? nullptr : tree;
            });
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
                s.fallbacks_tree = s.fallbacks.empty() ? nullptr : tree;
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
            std::uint8_t const bit = word == "anchors-valid" || word == "anchor-valid" ? AnchorStyle::anchors_valid
                : word == "anchors-visible" || word == "anchor-visible" ? AnchorStyle::anchors_visible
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
        return s.position_anchor.empty() ? "normal" : s.position_anchor;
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
        { "anchor-name", false, [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) {
                    s.names = anchor_style_of(from).names;
                    s.names_tree = anchor_style_of(from).names_tree;
                }); } },
        { "anchor-scope", false,
            [](S& to, S const& from) {
                edit_anchor_style(to, [&](AnchorStyle& s) {
                    s.scope = anchor_style_of(from).scope;
                    s.scope_names = anchor_style_of(from).scope_names;
                    s.scope_tree = anchor_style_of(from).scope_tree;
                });
            } },
        { "position-anchor", false,
            [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) {
                    s.position_anchor = anchor_style_of(from).position_anchor;
                    s.position_anchor_tree = anchor_style_of(from).position_anchor_tree;
                }); } },
        { "position-area", false, [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) { s.area = anchor_style_of(from).area; }); } },
        { "position-try-fallbacks", false,
            [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) {
                    s.fallbacks = anchor_style_of(from).fallbacks;
                    s.fallbacks_tree = anchor_style_of(from).fallbacks_tree;
                }); } },
        { "position-try-order", false,
            [](S& to, S const& from) { edit_anchor_style(to, [&](AnchorStyle& s) { s.try_order = anchor_style_of(from).try_order; }); } },
        { "position-try", false,
            [](S& to, S const& from) {
                edit_anchor_style(to, [&](AnchorStyle& s) {
                    s.try_order = anchor_style_of(from).try_order;
                    s.fallbacks = anchor_style_of(from).fallbacks;
                    s.fallbacks_tree = anchor_style_of(from).fallbacks_tree;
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
