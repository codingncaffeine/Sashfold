#include "bindings/Shorthands.h"

#include "bindings/Internal.h"
#include "bindings/SpecifiedValue.h"
#include "core/Ascii.h"
#include "css/Interpolation.h"
#include "css/StyleResolver.h"
#include "css/Token.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <unordered_map>
#include <utility>

namespace sashfold::bindings {

namespace {

using Type = css::Token::Type;
using Value = css::ComponentValue;
using Values = std::vector<Value>;

// --- Component values ---------------------------------------------------------------

std::string sides_text(std::string const& top, std::string const& right, std::string const& bottom, std::string const& left);

Value token_of(Type type)
{
    css::Token token;
    token.type = type;
    Value value;
    value.value = std::move(token);
    return value;
}

bool is_word(Value const& value, std::string_view word)
{
    return value.is_token(Type::Ident) && ascii_ci_equals(value.token().value, word);
}

bool is_one_of(Value const& value, std::initializer_list<std::string_view> words)
{
    if (!value.is_token(Type::Ident))
        return false;
    for (std::string_view const word : words) {
        if (ascii_ci_equals(value.token().value, word))
            return true;
    }
    return false;
}

bool is_slash(Value const& value) { return value.is_token(Type::Delim) && value.token().delim == U'/'; }

// The CSS-wide keywords (css-cascade-5 §7.3): a shorthand takes one alone.
bool is_wide(Value const& value)
{
    return is_one_of(value, { "inherit", "initial", "unset", "revert", "revert-layer", "revert-rule" });
}

bool is_wide_text(std::string_view text)
{
    for (std::string_view const word : { "inherit", "initial", "unset", "revert", "revert-layer", "revert-rule" }) {
        if (ascii_ci_equals(text, word))
            return true;
    }
    return false;
}

// A value's component values without the white space between them.
Values words_of(Values const& values)
{
    Values words;
    for (Value const& value : values) {
        if (!value.is_token(Type::Whitespace))
            words.push_back(value);
    }
    return words;
}

// Words as a value again: a space between two, none before a comma.
Values spaced(Values const& words)
{
    Values out;
    for (Value const& word : words) {
        if (word.is_token(Type::Whitespace))
            continue;
        if (!out.empty() && !word.is_token(Type::Comma))
            out.push_back(token_of(Type::Whitespace));
        out.push_back(word);
    }
    return out;
}

Values parsed(std::string_view text) { return spaced(words_of(css::parse_component_value_list(text))); }

Values one(Value const& value) { return Values { value }; }

// The items of a comma-separated list, each as its words.
std::vector<Values> split_commas(Values const& values)
{
    std::vector<Values> items(1);
    for (Value const& value : values) {
        if (value.is_token(Type::Comma))
            items.emplace_back();
        else if (!value.is_token(Type::Whitespace))
            items.back().push_back(value);
    }
    return items;
}

std::vector<Values> split_slashes(Values const& words)
{
    std::vector<Values> parts(1);
    for (Value const& word : words) {
        if (is_slash(word))
            parts.emplace_back();
        else
            parts.back().push_back(word);
    }
    return parts;
}

// Lists joined into one comma-separated value.
Values joined(std::vector<Values> const& items)
{
    Values out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            out.push_back(token_of(Type::Comma));
            out.push_back(token_of(Type::Whitespace));
        }
        Values const item = spaced(items[i]);
        out.insert(out.end(), item.begin(), item.end());
    }
    return out;
}

// Whether a value waits on a substitution: nothing can be said of what it
// gives a longhand until it is made (css-variables-1 §3.2).
bool waits(Values const& values)
{
    return std::any_of(values.begin(), values.end(), [](Value const& value) {
        if (value.is_function())
            return ascii_ci_equals(value.function().name, "var") || ascii_ci_equals(value.function().name, "env")
                || ascii_ci_equals(value.function().name, "attr") || waits(value.function().values);
        return value.is_block() && waits(value.block().values);
    });
}

// Whether a longhand takes a value, as the cascade itself judges it. The
// answers are kept: a page's sheets say the same few values over and over.
bool fits(std::string_view longhand, Values const& value)
{
    if (value.empty())
        return false;
    for (Value const& word : value) {
        if (is_wide(word))
            return false;
    }
    // The cascade's own answer comes from a change it sees in a style, and
    // the color every color starts as changes nothing.
    if (longhand.ends_with("color") && value.size() == 1 && is_word(value[0], "currentcolor"))
        return true;
    // What a token's kind alone settles is not asked of the cascade: a
    // sheet's borders name thousands of colors, each a question otherwise.
    if (value.size() == 1 && value[0].is_token()) {
        css::Token const& token = value[0].token();
        bool const hash = token.type == Type::Hash;
        bool const numeric = token.type == Type::Dimension || token.type == Type::Number || token.type == Type::Percentage;
        if (longhand.ends_with("-color") && longhand != "color")
            if (hash || numeric)
                return hash;
        if (longhand.ends_with("-style") && longhand != "font-style" && (hash || numeric))
            return false;
        // A line's width; a border image's takes numbers and percentages.
        if (longhand.ends_with("-width") && longhand != "border-image-width"
            && (longhand.starts_with("border-") || longhand.starts_with("outline") || longhand.starts_with("column-rule"))) {
            if (hash || token.type == Type::Percentage)
                return false;
            if (token.type == Type::Ident)
                return is_one_of(value[0], { "thin", "medium", "thick" });
            if (token.type == Type::Number)
                return token.numeric_value == 0;
        }
    }
    thread_local std::unordered_map<std::string, bool> known;
    std::string key(longhand);
    key += ':';
    key += css_values_text(value);
    if (auto const found = known.find(key); found != known.end())
        return found->second;
    if (known.size() > 8192)
        known.clear();
    bool const taken = css::declaration_is_supported(longhand, value);
    known.emplace(std::move(key), taken);
    return taken;
}

bool is_math(Value const& value) { return value.is_function() && is_math_function(value.function().name); }

// --- What a shorthand gives its longhands -------------------------------------------

struct Shared {
    std::vector<std::pair<std::string_view, Values>> parts;
    void give(std::string_view name, Values value) { parts.emplace_back(name, std::move(value)); }
    void give(std::string_view name, std::string_view text) { parts.emplace_back(name, parsed(text)); }
};

// One longhand of a shorthand whose values come in any order, with what it
// holds when the shorthand leaves it out.
struct Slot {
    std::string_view name;
    std::string_view initial;
};

// A shorthand of the form a || b || c. Its slots are in the order its
// value is written back in; `tried` is the order a word is offered to
// them, where a word could be more than one's (outline's `auto` is a style
// before it is a color). `none_left` is the value when every slot holds
// its initial value.
struct AnyOrder {
    std::string_view name;
    std::vector<Slot> slots;
    std::vector<std::size_t> tried;
    std::string_view none_left;
};

std::vector<AnyOrder> const& any_orders()
{
    static std::vector<AnyOrder> const table = [] {
        std::vector<AnyOrder> made;
        for (std::string_view const side : { "border-top", "border-right", "border-bottom", "border-left", "border-block-start",
                 "border-block-end", "border-inline-start", "border-inline-end", "column-rule" }) {
            std::vector<std::string_view> const* const names = css::shorthand_longhands(side);
            // The table lists column-rule's color first and a side's width first.
            bool const color_first = side == "column-rule";
            made.push_back({ side,
                { { (*names)[color_first ? 2 : 0], "medium" }, { (*names)[1], "none" }, { (*names)[color_first ? 0 : 2], "currentcolor" } },
                { 0, 1, 2 }, "medium" });
        }
        made.push_back({ "outline", { { "outline-color", "currentcolor" }, { "outline-style", "none" }, { "outline-width", "medium" } },
            { 1, 2, 0 }, "medium" });
        made.push_back({ "text-decoration",
            { { "text-decoration-line", "none" }, { "text-decoration-thickness", "auto" }, { "text-decoration-style", "solid" },
                { "text-decoration-color", "currentcolor" } },
            { 0, 2, 1, 3 }, "none" });
        made.push_back({ "flex-flow", { { "flex-direction", "row" }, { "flex-wrap", "nowrap" } }, { 0, 1 }, "row" });
        made.push_back({ "columns", { { "column-width", "auto" }, { "column-count", "auto" } }, { 0, 1 }, "auto" });
        made.push_back({ "text-emphasis", { { "text-emphasis-style", "none" }, { "text-emphasis-color", "currentcolor" } }, { 0, 1 }, "none" });
        made.push_back({ "text-wrap", { { "text-wrap-mode", "wrap" }, { "text-wrap-style", "auto" } }, { 0, 1 }, "wrap" });
        made.push_back({ "-webkit-text-stroke", { { "-webkit-text-stroke-width", "0px" }, { "-webkit-text-stroke-color", "currentcolor" } },
            { 0, 1 }, "0px" });
        made.push_back({ "list-style", { { "list-style-position", "outside" }, { "list-style-image", "none" }, { "list-style-type", "disc" } },
            { 0, 1, 2 }, "outside" });
        return made;
    }();
    return table;
}

AnyOrder const* any_order_of(std::string_view name)
{
    for (AnyOrder const& shorthand : any_orders()) {
        if (shorthand.name == name)
            return &shorthand;
    }
    return nullptr;
}

// The words from `at` on shared among the slots: each goes to a slot
// without a value that takes it, or is added to a slot that has one and
// takes it with the word (the lines of a text decoration). A word two
// slots would take (the `auto` of columns) is tried with each in turn.
bool place_words(AnyOrder const& shorthand, Values const& words, std::size_t at, std::vector<Values>& got)
{
    if (at == words.size())
        return true;
    Value const& word = words[at];
    for (std::size_t const i : shorthand.tried) {
        if (!got[i].empty() || !fits(shorthand.slots[i].name, one(word)))
            continue;
        got[i] = one(word);
        if (place_words(shorthand, words, at + 1, got))
            return true;
        got[i].clear();
    }
    for (std::size_t i = 0; i < got.size(); ++i) {
        if (got[i].empty())
            continue;
        Values const before = got[i];
        got[i].push_back(token_of(Type::Whitespace));
        got[i].push_back(word);
        if (fits(shorthand.slots[i].name, got[i]) && place_words(shorthand, words, at + 1, got))
            return true;
        got[i] = before;
    }
    return false;
}

// What each slot got, its initial value where nothing.
std::optional<std::vector<Values>> share_any_order(AnyOrder const& shorthand, Values const& words)
{
    std::vector<Values> got(shorthand.slots.size());
    if (words.size() > 8 || !place_words(shorthand, words, 0, got))
        return std::nullopt;
    for (std::size_t i = 0; i < got.size(); ++i) {
        if (got[i].empty())
            got[i] = parsed(shorthand.slots[i].initial);
    }
    return got;
}

// One to four values for the sides of a box: top, right, bottom, left.
bool share_sides(Shared& out, std::vector<std::string_view> const& names, Values const& words)
{
    if (words.empty() || words.size() > 4 || names.size() != 4)
        return false;
    std::size_t const n = words.size();
    std::size_t const pick[4] = { 0, n > 1 ? 1u : 0u, n > 2 ? 2u : 0u, n > 3 ? 3u : n > 1 ? 1u : 0u };
    for (std::size_t side = 0; side < 4; ++side) {
        if (!fits(names[side], one(words[pick[side]])))
            return false;
        out.give(names[side], one(words[pick[side]]));
    }
    return true;
}

// One or two values: a start and an end, or two axes.
bool share_pair(Shared& out, std::vector<std::string_view> const& names, Values const& words)
{
    if (words.empty() || words.size() > 2 || names.size() != 2)
        return false;
    for (std::size_t i = 0; i < 2; ++i) {
        Value const& word = words[i < words.size() ? i : 0];
        if (!fits(names[i], one(word)))
            return false;
        out.give(names[i], one(word));
    }
    return true;
}

bool is_sides(std::string_view name)
{
    for (std::string_view const known : { "margin", "padding", "inset", "border-width", "border-style", "border-color", "scroll-margin",
             "scroll-padding" }) {
        if (name == known)
            return true;
    }
    return false;
}

bool is_pair(std::string_view name)
{
    for (std::string_view const known : { "margin-block", "margin-inline", "padding-block", "padding-inline", "inset-block", "inset-inline",
             "scroll-margin-block", "scroll-margin-inline", "scroll-padding-block", "scroll-padding-inline", "border-block-width",
             "border-block-style", "border-block-color", "border-inline-width", "border-inline-style", "border-inline-color", "overflow",
             "overscroll-behavior", "gap" }) {
        if (name == known)
            return true;
    }
    return false;
}

constexpr std::array<Slot, 5> border_image_slots { Slot { "border-image-source", "none" }, Slot { "border-image-slice", "100%" },
    Slot { "border-image-width", "1" }, Slot { "border-image-outset", "0" }, Slot { "border-image-repeat", "stretch" } };

// border (css-backgrounds-3 §3.4): a width, a style and a color for all
// four sides, and the border image taken back to nothing.
bool share_border(Shared& out, Values const& words)
{
    AnyOrder const& top = *any_order_of("border-top");
    std::optional<std::vector<Values>> const got = share_any_order(top, words);
    if (!got)
        return false;
    static constexpr std::string_view sides[] = { "border-top", "border-right", "border-bottom", "border-left" };
    for (std::string_view const side : sides) {
        std::vector<std::string_view> const& names = *css::shorthand_longhands(side);
        for (std::size_t i = 0; i < 3; ++i)
            out.give(names[i], (*got)[i]);
    }
    for (Slot const& slot : border_image_slots)
        out.give(slot.name, slot.initial);
    return true;
}

// border-block and border-inline: a width, a style and a color for both
// of an axis's sides.
bool share_border_axis(Shared& out, std::string_view name, Values const& words)
{
    std::string const start = std::string(name) + "-start";
    std::string const end = std::string(name) + "-end";
    AnyOrder const* const first = any_order_of(start);
    AnyOrder const* const second = any_order_of(end);
    if (!first || !second)
        return false;
    std::optional<std::vector<Values>> const got = share_any_order(*first, words);
    if (!got)
        return false;
    for (std::size_t i = 0; i < 3; ++i) {
        out.give(first->slots[i].name, (*got)[i]);
        out.give(second->slots[i].name, (*got)[i]);
    }
    return true;
}

// border-radius (css-backgrounds-3 §4.1): one to four horizontal radii,
// and after a slash as many vertical ones.
bool share_border_radius(Shared& out, Values const& words)
{
    std::vector<Values> const axes = split_slashes(words);
    if (axes.size() > 2 || axes[0].empty() || axes[0].size() > 4 || (axes.size() == 2 && (axes[1].empty() || axes[1].size() > 4)))
        return false;
    auto const four = [](Values const& given) {
        std::size_t const n = given.size();
        return std::array<Value, 4> { given[0], given[n > 1 ? 1 : 0], given[n > 2 ? 2 : 0], given[n > 3 ? 3 : n > 1 ? 1 : 0] };
    };
    std::array<Value, 4> const across = four(axes[0]);
    std::array<Value, 4> const down = four(axes.size() == 2 ? axes[1] : axes[0]);
    std::vector<std::string_view> const& names = *css::shorthand_longhands("border-radius");
    for (std::size_t corner = 0; corner < 4; ++corner) {
        Values value = one(across[corner]);
        if (css_values_text(one(across[corner])) != css_values_text(one(down[corner]))) {
            value.push_back(token_of(Type::Whitespace));
            value.push_back(down[corner]);
        }
        if (!fits(names[corner], value))
            return false;
        out.give(names[corner], std::move(value));
    }
    return true;
}

// border-image (css-backgrounds-3 §6.7): a source, a slice with a width
// and an outset after slashes, and a repeat, in any order.
bool share_border_image(Shared& out, Values const& words)
{
    Values source, slice, width, outset, repeat;
    bool sliced = false;
    for (std::size_t i = 0; i < words.size();) {
        Value const& word = words[i];
        if (is_one_of(word, { "stretch", "repeat", "round", "space" })) {
            if (repeat.size() >= 2 || (!repeat.empty() && !is_one_of(words[i - 1], { "stretch", "repeat", "round", "space" })))
                return false;
            repeat.push_back(word);
            ++i;
            continue;
        }
        auto const slices = [](Value const& v) {
            return v.is_token(Type::Number) || v.is_token(Type::Percentage) || is_word(v, "fill") || is_math(v);
        };
        if (slices(word) && !sliced) {
            sliced = true;
            while (i < words.size() && slices(words[i]))
                slice.push_back(words[i++]);
            if (i < words.size() && is_slash(words[i])) {
                ++i;
                while (i < words.size() && !is_slash(words[i]) && fits("border-image-width", one(words[i])) && width.size() < 4)
                    width.push_back(words[i++]);
                if (i < words.size() && is_slash(words[i])) {
                    ++i;
                    while (i < words.size() && fits("border-image-outset", one(words[i])) && outset.size() < 4)
                        outset.push_back(words[i++]);
                    if (outset.empty())
                        return false;
                } else if (width.empty()) {
                    return false;
                }
            }
            continue;
        }
        if (source.empty() && fits("border-image-source", one(word))) {
            source = one(word);
            ++i;
            continue;
        }
        return false;
    }
    Values const* const given[] = { &source, &slice, &width, &outset, &repeat };
    for (std::size_t i = 0; i < border_image_slots.size(); ++i) {
        if (given[i]->empty())
            out.give(border_image_slots[i].name, border_image_slots[i].initial);
        else
            out.give(border_image_slots[i].name, spaced(*given[i]));
    }
    return true;
}

bool is_position_word(Value const& value)
{
    return is_one_of(value, { "left", "right", "top", "bottom", "center" }) || value.is_token(Type::Dimension)
        || value.is_token(Type::Percentage) || value.is_token(Type::Number) || is_math(value);
}

bool is_size_word(Value const& value)
{
    return is_one_of(value, { "auto", "cover", "contain" }) || value.is_token(Type::Dimension) || value.is_token(Type::Percentage)
        || value.is_token(Type::Number) || is_math(value);
}

// One layer of background or mask (css-backgrounds-3 §3.10, css-masking-1
// §6.9): what it says of each list, nothing where it says nothing.
struct Layer {
    Values image, position, size, repeat, attachment, origin, clip, composite, mode, color;
    bool clip_given = false;
};

std::optional<Layer> read_layer(Values const& words, bool mask, bool last, std::string_view prefix)
{
    std::string const image_name = std::string(prefix) + "-image";
    Layer layer;
    for (std::size_t i = 0; i < words.size();) {
        Value const& word = words[i];
        bool const box = mask ? is_one_of(word, { "border-box", "padding-box", "content-box", "fill-box", "stroke-box", "view-box" })
                              : is_one_of(word, { "border-box", "padding-box", "content-box" });
        if (box) {
            if (layer.origin.empty()) {
                layer.origin = one(word);
                if (!layer.clip_given)
                    layer.clip = one(word);
            } else if (!layer.clip_given) {
                layer.clip = one(word);
                layer.clip_given = true;
            } else {
                return std::nullopt;
            }
            ++i;
            continue;
        }
        // A box only the clip takes.
        if (mask ? is_word(word, "no-clip") : is_one_of(word, { "text", "border-area" })) {
            if (layer.clip_given)
                return std::nullopt;
            layer.clip = one(word);
            layer.clip_given = true;
            ++i;
            continue;
        }
        if (!mask && layer.attachment.empty() && is_one_of(word, { "scroll", "fixed", "local" })) {
            layer.attachment = one(word);
            ++i;
            continue;
        }
        if (layer.repeat.empty() && is_one_of(word, { "repeat-x", "repeat-y", "repeat", "space", "round", "no-repeat" })) {
            layer.repeat.push_back(word);
            ++i;
            if (!is_one_of(word, { "repeat-x", "repeat-y" }) && i < words.size()
                && is_one_of(words[i], { "repeat", "space", "round", "no-repeat" }))
                layer.repeat.push_back(words[i++]);
            continue;
        }
        if (mask && layer.composite.empty() && fits(std::string(prefix) + "-composite", one(word))) {
            layer.composite = one(word);
            ++i;
            continue;
        }
        if (mask && prefix == "mask" && layer.mode.empty() && is_one_of(word, { "alpha", "luminance", "match-source" })) {
            layer.mode = one(word);
            ++i;
            continue;
        }
        if (layer.position.empty() && is_position_word(word)) {
            while (i < words.size() && is_position_word(words[i]) && layer.position.size() < 4)
                layer.position.push_back(words[i++]);
            if (i < words.size() && is_slash(words[i])) {
                ++i;
                while (i < words.size() && is_size_word(words[i]) && layer.size.size() < 2)
                    layer.size.push_back(words[i++]);
                if (layer.size.empty())
                    return std::nullopt;
            }
            continue;
        }
        if (layer.image.empty() && fits(image_name, one(word))) {
            layer.image = one(word);
            ++i;
            continue;
        }
        if (!mask && last && layer.color.empty() && fits("background-color", one(word))) {
            layer.color = one(word);
            ++i;
            continue;
        }
        return std::nullopt;
    }
    return layer;
}

bool share_layers(Shared& out, Values const& value, bool mask, std::string_view prefix)
{
    std::vector<Values> const items = split_commas(value);
    std::vector<Values> images, positions, sizes, repeats, attachments, origins, clips, composites, modes;
    Values color;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (items[i].empty())
            return false;
        std::optional<Layer> const layer = read_layer(items[i], mask, i + 1 == items.size(), prefix);
        if (!layer)
            return false;
        auto const or_else = [](Values const& given, std::string_view initial) { return given.empty() ? parsed(initial) : given; };
        images.push_back(or_else(layer->image, "none"));
        positions.push_back(or_else(layer->position, "0% 0%"));
        sizes.push_back(or_else(layer->size, "auto"));
        repeats.push_back(or_else(layer->repeat, "repeat"));
        attachments.push_back(or_else(layer->attachment, "scroll"));
        origins.push_back(or_else(layer->origin, mask ? "border-box" : "padding-box"));
        clips.push_back(or_else(layer->clip, "border-box"));
        composites.push_back(or_else(layer->composite, prefix == "mask" ? "add" : "source-over"));
        modes.push_back(or_else(layer->mode, "match-source"));
        color = layer->color;
    }
    std::string const stem(prefix);
    auto const give = [&](std::string_view part, std::vector<Values> const& list) {
        // The name must outlive the list: the table's own text is given.
        for (std::string_view const name : *css::shorthand_longhands(prefix)) {
            if (name == stem + std::string(part))
                out.give(name, joined(list));
        }
    };
    give("-image", images);
    give("-position", positions);
    give("-size", sizes);
    give("-repeat", repeats);
    give("-origin", origins);
    give("-clip", clips);
    if (mask) {
        give("-composite", composites);
        give("-mode", modes);
    } else {
        give("-attachment", attachments);
        out.give("background-color", color.empty() ? parsed("transparent") : color);
    }
    return true;
}

// font (css-fonts-4 §2.12): a style, small-caps, a weight and a width in
// any order, then the size, a line height after a slash, and the family.
bool share_font(Shared& out, Values const& words)
{
    Values style, caps, weight, stretch;
    std::size_t i = 0;
    for (std::size_t taken = 0; i < words.size() && taken < 4; ++taken) {
        Value const& word = words[i];
        if (is_word(word, "normal")) {
            ++i;
        } else if (style.empty() && is_one_of(word, { "italic", "oblique" })) {
            style = one(word);
            ++i;
            if (is_word(word, "oblique") && i < words.size() && (words[i].is_token(Type::Dimension) || is_math(words[i]))
                && fits("font-style", spaced({ word, words[i] })))
                style = spaced({ word, words[i++] });
        } else if (caps.empty() && is_word(word, "small-caps")) {
            caps = one(word);
            ++i;
        } else if (weight.empty() && (is_one_of(word, { "bold", "bolder", "lighter" }) || word.is_token(Type::Number)
                       || (is_math(word) && fits("font-weight", one(word)) && !fits("font-size", one(word))))) {
            weight = one(word);
            ++i;
        } else if (stretch.empty()
            && is_one_of(word, { "ultra-condensed", "extra-condensed", "condensed", "semi-condensed", "semi-expanded", "expanded",
                   "extra-expanded", "ultra-expanded" })) {
            stretch = one(word);
            ++i;
        } else {
            break;
        }
    }
    if (i >= words.size() || !fits("font-size", one(words[i])))
        return false;
    Values const size = one(words[i++]);
    Values line_height;
    if (i < words.size() && is_slash(words[i])) {
        if (i + 1 >= words.size())
            return false;
        line_height = one(words[i + 1]);
        i += 2;
    }
    Values const family = spaced(Values(words.begin() + static_cast<std::ptrdiff_t>(i), words.end()));
    if (family.empty())
        return false;
    auto const or_normal = [](Values const& given) { return given.empty() ? parsed("normal") : given; };
    out.give("font-style", or_normal(style));
    out.give("font-variant-caps", or_normal(caps));
    out.give("font-weight", or_normal(weight));
    out.give("font-stretch", or_normal(stretch));
    out.give("font-size", size);
    out.give("line-height", or_normal(line_height));
    out.give("font-family", family);
    for (std::string_view const reset : { "font-variant-ligatures", "font-variant-numeric", "font-variant-east-asian",
             "font-variant-alternates", "font-variant-position" })
        out.give(reset, "normal");
    return true;
}

// font-variant (css-fonts-4 §6.11): normal, none, or the words of its
// longhands in any order.
bool share_font_variant(Shared& out, Values const& words)
{
    std::vector<std::string_view> const& names = *css::shorthand_longhands("font-variant");
    if (words.size() == 1 && is_one_of(words[0], { "normal", "none" })) {
        for (std::string_view const name : names)
            out.give(name, name == "font-variant-ligatures" && is_word(words[0], "none") ? "none" : "normal");
        return true;
    }
    AnyOrder all { "font-variant", {}, {}, "normal" };
    for (std::size_t i = 0; i < names.size(); ++i) {
        all.slots.push_back({ names[i], "normal" });
        all.tried.push_back(i);
    }
    for (Value const& word : words) {
        if (is_one_of(word, { "normal", "none" }))
            return false;
    }
    std::optional<std::vector<Values>> const got = share_any_order(all, words);
    if (!got)
        return false;
    for (std::size_t i = 0; i < names.size(); ++i)
        out.give(names[i], (*got)[i]);
    return true;
}

// font-synthesis (css-fonts-4 §8.5): none, or each kind of synthesis let.
bool share_font_synthesis(Shared& out, Values const& words)
{
    static constexpr std::pair<std::string_view, std::string_view> kinds[] = { { "weight", "font-synthesis-weight" },
        { "style", "font-synthesis-style" }, { "small-caps", "font-synthesis-small-caps" }, { "position", "font-synthesis-position" } };
    bool const none = words.size() == 1 && is_word(words[0], "none");
    for (auto const& [word, name] : kinds) {
        bool const named = std::any_of(words.begin(), words.end(), [&](Value const& v) { return is_word(v, word); });
        out.give(name, named && !none ? "auto" : "none");
    }
    if (none)
        return true;
    for (Value const& word : words) {
        if (!is_one_of(word, { "weight", "style", "small-caps", "position" }))
            return false;
    }
    return true;
}

// flex (css-flexbox-1 §7.1): none, or a grow and a shrink factor and a basis.
bool share_flex(Shared& out, Values const& words)
{
    if (words.size() == 1 && is_word(words[0], "none")) {
        out.give("flex-grow", "0");
        out.give("flex-shrink", "0");
        out.give("flex-basis", "auto");
        return true;
    }
    if (words.size() > 3)
        return false;
    Values grow, shrink, basis;
    for (std::size_t i = 0; i < words.size(); ++i) {
        Value const& word = words[i];
        bool const number = word.is_token(Type::Number) || (is_math(word) && fits("flex-grow", one(word)) && !fits("flex-basis", one(word)));
        if (number && grow.empty() && (i == 0 || !basis.empty())) {
            grow = one(word);
        } else if (number && !grow.empty() && shrink.empty() && i > 0 && css_values_text(one(words[i - 1])) == css_values_text(grow)) {
            shrink = one(word);
        } else if (basis.empty() && word.is_token(Type::Number) && word.token().numeric_value == 0 && !grow.empty() && !shrink.empty()) {
            // A third number can only be the basis, and only a zero is a length.
            basis = parsed("0px");
        } else if (basis.empty() && !number && fits("flex-basis", one(word))) {
            basis = one(word);
        } else {
            return false;
        }
    }
    out.give("flex-grow", grow.empty() ? parsed("1") : grow);
    out.give("flex-shrink", shrink.empty() ? parsed("1") : shrink);
    out.give("flex-basis", basis.empty() ? parsed("0%") : basis);
    return true;
}

// Whether a grid line is a name alone, which the line after it then takes
// when it is left out (css-grid-2 §8.4).
bool is_line_name(Values const& line)
{
    return line.size() == 1 && line[0].is_token(Type::Ident) && !is_one_of(line[0], { "auto", "span" });
}

// grid-row, grid-column and grid-area: lines between slashes.
bool share_grid_lines(Shared& out, std::vector<std::string_view> const& names, Values const& words)
{
    std::vector<Values> lines = split_slashes(words);
    if (lines.size() > names.size())
        return false;
    for (Values const& line : lines) {
        if (line.empty())
            return false;
    }
    // grid-area's order is row-start / column-start / row-end / column-end:
    // a line left out takes the one it pairs with.
    auto const left_out = [&](std::size_t from) { return is_line_name(lines[from]) ? lines[from] : parsed("auto"); };
    if (names.size() == 2) {
        if (lines.size() < 2)
            lines.push_back(left_out(0));
    } else {
        if (lines.size() < 2)
            lines.push_back(left_out(0));
        if (lines.size() < 3)
            lines.push_back(left_out(0));
        if (lines.size() < 4)
            lines.push_back(left_out(1));
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (!fits(names[i], spaced(lines[i])) && !(lines[i].size() == 1 && is_word(lines[i][0], "auto")))
            return false;
        out.give(names[i], spaced(lines[i]));
    }
    return true;
}

bool is_names_block(Value const& value) { return value.is_block() && value.block().open == Type::OpenSquare; }

// grid-template (css-grid-2 §7.4): none, rows / columns, or the areas a
// row at a time with each row's size after its string.
bool share_grid_template(Shared& out, Values const& words)
{
    if (words.size() == 1 && is_word(words[0], "none")) {
        out.give("grid-template-rows", "none");
        out.give("grid-template-columns", "none");
        out.give("grid-template-areas", "none");
        return true;
    }
    std::vector<Values> const sides = split_slashes(words);
    bool const strings = std::any_of(words.begin(), words.end(), [](Value const& v) { return v.is_token(Type::String); });
    if (!strings) {
        if (sides.size() != 2 || sides[0].empty() || sides[1].empty())
            return false;
        out.give("grid-template-rows", spaced(sides[0]));
        out.give("grid-template-columns", spaced(sides[1]));
        out.give("grid-template-areas", "none");
        return true;
    }
    if (sides.size() > 2 || (sides.size() == 2 && sides[1].empty()))
        return false;
    Values rows, areas;
    Values pending_names; // the names after one row's size and before the next's string are one set of names
    auto const flush_names = [&] {
        if (pending_names.empty())
            return;
        css::SimpleBlock block;
        block.open = Type::OpenSquare;
        block.values = spaced(pending_names);
        Value value;
        value.value = std::move(block);
        rows.push_back(std::move(value));
        pending_names.clear();
    };
    for (std::size_t i = 0; i < sides[0].size();) {
        while (i < sides[0].size() && is_names_block(sides[0][i])) {
            Values const names = words_of(sides[0][i].block().values);
            pending_names.insert(pending_names.end(), names.begin(), names.end());
            ++i;
        }
        if (i >= sides[0].size())
            break;
        if (!sides[0][i].is_token(Type::String))
            return false;
        areas.push_back(sides[0][i++]);
        flush_names();
        if (i < sides[0].size() && !sides[0][i].is_token(Type::String) && !is_names_block(sides[0][i]))
            rows.push_back(sides[0][i++]);
        else
            rows.push_back(parsed("auto").front());
        if (i < sides[0].size() && is_names_block(sides[0][i])) {
            Values const names = words_of(sides[0][i].block().values);
            pending_names.insert(pending_names.end(), names.begin(), names.end());
            ++i;
        }
    }
    flush_names();
    if (areas.empty())
        return false;
    out.give("grid-template-rows", spaced(rows));
    out.give("grid-template-columns", sides.size() == 2 ? spaced(sides[1]) : parsed("none"));
    out.give("grid-template-areas", spaced(areas));
    return true;
}

// grid (css-grid-2 §7.8): a grid-template, or one axis's tracks with the
// other axis filled automatically.
bool share_grid(Shared& out, Values const& words)
{
    bool const flows = std::any_of(words.begin(), words.end(), [](Value const& v) { return is_word(v, "auto-flow"); });
    if (!flows) {
        if (!share_grid_template(out, words))
            return false;
        out.give("grid-auto-flow", "row");
        out.give("grid-auto-rows", "auto");
        out.give("grid-auto-columns", "auto");
        return true;
    }
    std::vector<Values> const sides = split_slashes(words);
    if (sides.size() != 2 || sides[0].empty() || sides[1].empty())
        return false;
    bool const rows_flow = std::any_of(sides[0].begin(), sides[0].end(), [](Value const& v) { return is_word(v, "auto-flow"); });
    Values const& flowing = sides[rows_flow ? 0 : 1];
    Values const& tracks = sides[rows_flow ? 1 : 0];
    bool dense = false;
    Values automatic;
    for (Value const& word : flowing) {
        if (is_word(word, "auto-flow"))
            continue;
        if (is_word(word, "dense") && !dense)
            dense = true;
        else
            automatic.push_back(word);
    }
    for (Value const& word : tracks) {
        if (is_one_of(word, { "auto-flow", "dense" }))
            return false;
    }
    out.give("grid-template-areas", "none");
    out.give("grid-auto-flow", std::string(rows_flow ? "row" : "column") + (dense ? " dense" : ""));
    out.give(rows_flow ? "grid-template-rows" : "grid-template-columns", "none");
    out.give(rows_flow ? "grid-template-columns" : "grid-template-rows", spaced(tracks));
    out.give(rows_flow ? "grid-auto-rows" : "grid-auto-columns", automatic.empty() ? parsed("auto") : spaced(automatic));
    out.give(rows_flow ? "grid-auto-columns" : "grid-auto-rows", "auto");
    return true;
}

bool is_time(Value const& value)
{
    return value.is_token(Type::Dimension) && (ascii_ci_equals(value.token().unit, "s") || ascii_ci_equals(value.token().unit, "ms"));
}

// transition (css-transitions-1 §2.5): a property, a duration, an easing,
// a delay and a behavior an item, in any order; the first time is the
// duration.
bool share_transition(Shared& out, Values const& value)
{
    std::vector<Values> properties, durations, easings, delays, behaviors;
    std::vector<Values> const items = split_commas(value);
    for (Values const& item : items) {
        if (item.empty())
            return false;
        Values property, duration, easing, delay, behavior;
        for (Value const& word : item) {
            bool const time = is_time(word) || (is_math(word) && fits("transition-duration", one(word)));
            if (time && duration.empty()) {
                duration = one(word);
            } else if (time && delay.empty()) {
                delay = one(word);
            } else if (easing.empty() && (word.is_function() || is_one_of(word, { "ease", "linear", "ease-in", "ease-out", "ease-in-out", "step-start", "step-end" }))
                && fits("transition-timing-function", one(word))) {
                easing = one(word);
            } else if (behavior.empty() && is_one_of(word, { "normal", "allow-discrete" })) {
                behavior = one(word);
            } else if (property.empty() && word.is_token(Type::Ident)) {
                if (is_word(word, "none") && items.size() != 1)
                    return false;
                property = one(word);
            } else {
                return false;
            }
        }
        auto const or_else = [](Values const& given, std::string_view initial) { return given.empty() ? parsed(initial) : given; };
        properties.push_back(or_else(property, "all"));
        durations.push_back(or_else(duration, "0s"));
        easings.push_back(or_else(easing, "ease"));
        delays.push_back(or_else(delay, "0s"));
        behaviors.push_back(or_else(behavior, "normal"));
    }
    out.give("transition-property", joined(properties));
    out.give("transition-duration", joined(durations));
    out.give("transition-timing-function", joined(easings));
    out.give("transition-delay", joined(delays));
    out.give("transition-behavior", joined(behaviors));
    return true;
}

// list-style (css-lists-3 §3.4): a position, an image and a type in any
// order; a `none` is the image's or the type's, whichever has no value.
bool share_list_style(Shared& out, Values const& words)
{
    Values position, image, type;
    std::size_t nones = 0;
    for (Value const& word : words) {
        if (is_word(word, "none"))
            ++nones;
        else if (position.empty() && is_one_of(word, { "inside", "outside" }))
            position = one(word);
        else if (image.empty() && !word.is_token(Type::Ident) && !word.is_token(Type::String) && fits("list-style-image", one(word)))
            image = one(word);
        else if (type.empty() && fits("list-style-type", one(word)))
            type = one(word);
        else
            return false;
    }
    if (nones > (type.empty() ? 1u : 0u) + (image.empty() ? 1u : 0u))
        return false;
    if (nones != 0 && type.empty())
        type = parsed("none");
    out.give("list-style-position", position.empty() ? parsed("outside") : position);
    out.give("list-style-image", image.empty() ? parsed("none") : image);
    out.give("list-style-type", type.empty() ? parsed("disc") : type);
    return true;
}

bool share(Shared& out, std::string_view name, Values const& value, Values const& words)
{
    std::vector<std::string_view> const& names = *css::shorthand_longhands(name);
    if (is_sides(name))
        return share_sides(out, names, words);
    if (is_pair(name))
        return share_pair(out, names, words);
    if (name == "border")
        return share_border(out, words);
    if (name == "border-block" || name == "border-inline")
        return share_border_axis(out, name, words);
    if (name == "border-radius")
        return share_border_radius(out, words);
    if (name == "border-image")
        return share_border_image(out, words);
    if (name == "background")
        return share_layers(out, value, false, "background");
    if (name == "mask" || name == "-webkit-mask")
        return share_layers(out, value, true, name);
    if (name == "font")
        return share_font(out, words);
    if (name == "font-variant")
        return share_font_variant(out, words);
    if (name == "font-synthesis")
        return share_font_synthesis(out, words);
    if (name == "flex")
        return share_flex(out, words);
    if (name == "grid-row" || name == "grid-column" || name == "grid-area")
        return share_grid_lines(out, names, words);
    if (name == "grid-template")
        return share_grid_template(out, words);
    if (name == "grid")
        return share_grid(out, words);
    if (name == "transition")
        return share_transition(out, value);
    if (name == "list-style")
        return share_list_style(out, words);
    if (name == "marker") {
        for (std::string_view const part : names)
            out.give(part, spaced(words));
        return true;
    }
    if (name == "container") {
        std::vector<Values> const sides = split_slashes(words);
        if (sides.size() > 2 || sides[0].empty() || (sides.size() == 2 && sides[1].empty()))
            return false;
        out.give("container-name", spaced(sides[0]));
        out.give("container-type", sides.size() == 2 ? spaced(sides[1]) : parsed("normal"));
        return true;
    }
    if (name == "contain-intrinsic-size") {
        // Each axis is a length or none, with an `auto` before it or not.
        std::vector<Values> axes;
        for (std::size_t i = 0; i < words.size();) {
            Values axis = one(words[i++]);
            if (is_word(axis[0], "auto") && i < words.size())
                axis.push_back(words[i++]);
            axes.push_back(std::move(axis));
        }
        if (axes.empty() || axes.size() > 2)
            return false;
        out.give(names[0], spaced(axes[0]));
        out.give(names[1], spaced(axes[axes.size() - 1]));
        return true;
    }
    if (AnyOrder const* const shorthand = any_order_of(name)) {
        std::optional<std::vector<Values>> const got = share_any_order(*shorthand, words);
        if (!got)
            return false;
        for (std::size_t i = 0; i < shorthand->slots.size(); ++i)
            out.give(shorthand->slots[i].name, (*got)[i]);
        return true;
    }
    return false;
}

// --- A shorthand's value from its longhands' ----------------------------------------

std::string sides_text(std::string const& top, std::string const& right, std::string const& bottom, std::string const& left)
{
    if (left != right)
        return top + " " + right + " " + bottom + " " + left;
    if (top != bottom)
        return top + " " + right + " " + bottom;
    if (top != right)
        return top + " " + right;
    return top;
}

using Read = std::function<std::string(std::string_view)>;

bool same(std::string_view a, std::string_view b) { return ascii_ci_equals(a, b); }

// The slots that do not hold their initial value, in their order.
std::string any_order_text(AnyOrder const& shorthand, Read const& value_of)
{
    std::string out;
    for (Slot const& slot : shorthand.slots) {
        std::string const value = value_of(slot.name);
        if (same(value, slot.initial))
            continue;
        if (!out.empty())
            out += ' ';
        out += value;
    }
    return out.empty() ? std::string(shorthand.none_left) : out;
}

// A comma-separated value's items as text.
std::vector<std::string> list_items(std::string const& text)
{
    std::vector<std::string> items;
    for (Values const& item : split_commas(css::parse_component_value_list(text)))
        items.push_back(css_values_text(spaced(item)));
    return items;
}

// One to four values in as few as say them, a `fill` after them.
std::string fewest_sides(std::string const& text)
{
    Values const words = words_of(css::parse_component_value_list(text));
    std::vector<std::string> sides;
    bool fill = false;
    for (Value const& word : words) {
        if (is_word(word, "fill"))
            fill = true;
        else
            sides.push_back(css_values_text(one(word)));
    }
    if (sides.empty() || sides.size() > 4)
        return text;
    std::size_t const n = sides.size();
    std::string const out = sides_text(sides[0], sides[n > 1 ? 1 : 0], sides[n > 2 ? 2 : 0], sides[n > 3 ? 3 : n > 1 ? 1 : 0]);
    return fill ? out + " fill" : out;
}

std::optional<std::string> border_image_text(Read const& value_of)
{
    std::string const source = value_of("border-image-source");
    std::string const slice = fewest_sides(value_of("border-image-slice"));
    std::string const width = fewest_sides(value_of("border-image-width"));
    std::string const outset = fewest_sides(value_of("border-image-outset"));
    std::string repeat = value_of("border-image-repeat");
    if (Values const axes = words_of(css::parse_component_value_list(repeat));
        axes.size() == 2 && css_values_text(one(axes[0])) == css_values_text(one(axes[1])))
        repeat = css_values_text(one(axes[0]));
    std::string out;
    auto const add = [&](std::string const& part) {
        if (!out.empty())
            out += ' ';
        out += part;
    };
    if (!same(source, "none"))
        add(source);
    bool const widened = !same(width, "1");
    bool const set_out = !same(outset, "0");
    if (!same(slice, "100%") || widened || set_out) {
        add(slice);
        if (widened)
            out += " / " + width;
        if (set_out)
            out += (widened ? " / " : " / / ") + outset;
    }
    if (!same(repeat, "stretch"))
        add(repeat);
    return out.empty() ? std::string("none") : out;
}

std::optional<std::string> border_radius_text(Read const& value_of)
{
    std::array<std::string, 4> across, down;
    std::vector<std::string_view> const& names = *css::shorthand_longhands("border-radius");
    bool round = true;
    for (std::size_t corner = 0; corner < 4; ++corner) {
        Values const words = words_of(css::parse_component_value_list(value_of(names[corner])));
        if (words.empty() || words.size() > 2)
            return std::nullopt;
        across[corner] = css_values_text(one(words[0]));
        down[corner] = css_values_text(one(words[words.size() - 1]));
        round = round && across[corner] == down[corner];
    }
    std::string out = sides_text(across[0], across[1], across[2], across[3]);
    if (!round)
        out += " / " + sides_text(down[0], down[1], down[2], down[3]);
    return out;
}

std::optional<std::string> layers_text(Read const& value_of, bool mask, std::string_view prefix)
{
    std::string const stem(prefix);
    auto const list = [&](std::string_view part) { return list_items(value_of(stem + std::string(part))); };
    std::vector<std::string> const images = list("-image");
    std::vector<std::string> const positions = list("-position");
    std::vector<std::string> const sizes = list("-size");
    std::vector<std::string> const repeats = list("-repeat");
    std::vector<std::string> const origins = list("-origin");
    std::vector<std::string> const clips = list("-clip");
    std::vector<std::string> const attachments = mask ? std::vector<std::string> {} : list("-attachment");
    std::vector<std::string> const composites = mask ? list("-composite") : std::vector<std::string> {};
    std::vector<std::string> const modes = mask && prefix == "mask" ? list("-mode") : std::vector<std::string> {};
    std::size_t const count = images.size();
    for (std::vector<std::string> const* const other : { &positions, &sizes, &repeats, &origins, &clips }) {
        if (other->size() != count)
            return std::nullopt;
    }
    if ((!mask && attachments.size() != count) || (mask && composites.size() != count) || (!modes.empty() && modes.size() != count))
        return std::nullopt;
    std::string const origin_initial = mask ? "border-box" : "padding-box";
    std::string out;
    for (std::size_t i = 0; i < count; ++i) {
        std::string layer;
        auto const add = [&](std::string const& part) {
            if (!layer.empty())
                layer += ' ';
            layer += part;
        };
        if (!same(images[i], "none"))
            add(images[i]);
        bool const sized = !same(sizes[i], "auto");
        if (!same(positions[i], "0% 0%") || sized)
            add(positions[i]);
        if (sized) {
            // A lone length is the width; the shorthand says the height too.
            bool const lone = !mask && sizes[i].find(' ') == std::string::npos && !same(sizes[i], "cover") && !same(sizes[i], "contain");
            layer += " / " + sizes[i] + (lone ? " auto" : "");
        }
        if (!same(repeats[i], "repeat"))
            add(repeats[i]);
        if (!mask && !same(attachments[i], "scroll"))
            add(attachments[i]);
        if (mask && same(origins[i], origin_initial) && same(clips[i], "no-clip")) {
            add(clips[i]);
        } else if (!same(origins[i], origin_initial) || !same(clips[i], "border-box")) {
            add(origins[i]);
            if (!same(origins[i], clips[i]))
                add(clips[i]);
        }
        if (mask && !same(composites[i], prefix == "mask" ? "add" : "source-over"))
            add(composites[i]);
        if (!modes.empty() && !same(modes[i], "match-source"))
            add(modes[i]);
        if (!mask && i + 1 == count) {
            std::string const color = value_of("background-color");
            if (!same(color, "transparent") && color != "rgba(0, 0, 0, 0)")
                add(color);
        }
        if (layer.empty())
            layer = "none";
        if (i != 0)
            out += ", ";
        out += layer;
    }
    return out;
}

std::optional<std::string> font_text(Read const& value_of)
{
    for (std::string_view const reset : { "font-variant-ligatures", "font-variant-numeric", "font-variant-east-asian",
             "font-variant-alternates", "font-variant-position" }) {
        if (!same(value_of(reset), "normal"))
            return std::nullopt;
    }
    std::string const caps = value_of("font-variant-caps");
    std::string const stretch = value_of("font-stretch");
    if (!same(caps, "normal") && !same(caps, "small-caps"))
        return std::nullopt;
    // Only a keyword of font-stretch is a width the shorthand takes.
    if (stretch.find_first_of("0123456789(") != std::string::npos)
        return std::nullopt;
    std::string out;
    for (std::string const& part : { value_of("font-style"), caps, value_of("font-weight"), stretch }) {
        if (!same(part, "normal"))
            out += part + " ";
    }
    out += value_of("font-size");
    if (std::string const line_height = value_of("line-height"); !same(line_height, "normal"))
        out += " / " + line_height;
    return out + " " + value_of("font-family");
}

std::optional<std::string> font_variant_text(Read const& value_of)
{
    std::vector<std::string_view> const& names = *css::shorthand_longhands("font-variant");
    std::string out;
    bool none = false;
    for (std::string_view const name : names) {
        std::string const value = value_of(name);
        if (same(value, "normal"))
            continue;
        if (name == "font-variant-ligatures" && same(value, "none"))
            none = true;
        if (!out.empty())
            out += ' ';
        out += value;
    }
    if (none && out != "none")
        return std::nullopt; // no value of the shorthand says none with anything else
    return out.empty() ? std::string("normal") : out;
}

std::optional<std::string> font_synthesis_text(Read const& value_of)
{
    static constexpr std::pair<std::string_view, std::string_view> kinds[] = { { "weight", "font-synthesis-weight" },
        { "style", "font-synthesis-style" }, { "small-caps", "font-synthesis-small-caps" }, { "position", "font-synthesis-position" } };
    std::string out;
    for (auto const& [word, name] : kinds) {
        std::string const value = value_of(name);
        if (same(value, "none"))
            continue;
        if (!same(value, "auto"))
            return std::nullopt;
        if (!out.empty())
            out += ' ';
        out += word;
    }
    return out.empty() ? std::string("none") : out;
}

bool is_name_text(std::string const& text)
{
    Values const words = words_of(css::parse_component_value_list(text));
    return is_line_name(words);
}

std::optional<std::string> grid_lines_text(std::vector<std::string_view> const& names, Read const& value_of)
{
    std::vector<std::string> lines;
    for (std::string_view const name : names)
        lines.push_back(value_of(name));
    // A line is left out when it is what leaving it out gives it.
    auto const implied = [&](std::size_t line, std::size_t from) {
        return is_name_text(lines[from]) ? lines[line] == lines[from] : same(lines[line], "auto");
    };
    std::size_t count = lines.size();
    if (lines.size() == 2) {
        if (implied(1, 0))
            count = 1;
    } else if (implied(3, 1)) {
        count = 3;
        if (implied(2, 0)) {
            count = 2;
            if (implied(1, 0))
                count = 1;
        }
    }
    std::string out = lines[0];
    for (std::size_t i = 1; i < count; ++i)
        out += " / " + lines[i];
    return out;
}

std::optional<std::string> grid_template_text(Read const& value_of)
{
    std::string const rows = value_of("grid-template-rows");
    std::string const columns = value_of("grid-template-columns");
    std::string const areas = value_of("grid-template-areas");
    if (same(areas, "none")) {
        if (same(rows, "none") && same(columns, "none"))
            return std::string("none");
        return rows + " / " + columns;
    }
    // Each row's string with its size: one size a string, no repeats.
    Values const strings = words_of(css::parse_component_value_list(areas));
    Values const tracks = words_of(css::parse_component_value_list(rows));
    std::string out;
    std::size_t row = 0;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (is_names_block(tracks[i])) {
            out += (out.empty() ? "" : " ") + css_values_text(one(tracks[i]));
            continue;
        }
        if (row >= strings.size() || (tracks[i].is_function() && ascii_ci_equals(tracks[i].function().name, "repeat")))
            return std::nullopt;
        out += (out.empty() ? "" : " ") + css_values_text(one(strings[row++]));
        if (!is_word(tracks[i], "auto"))
            out += " " + css_values_text(one(tracks[i]));
    }
    if (row != strings.size())
        return std::nullopt;
    if (!same(columns, "none"))
        out += " / " + columns;
    return out;
}

std::optional<std::string> grid_text(Read const& value_of)
{
    std::string const flow = value_of("grid-auto-flow");
    std::string const auto_rows = value_of("grid-auto-rows");
    std::string const auto_columns = value_of("grid-auto-columns");
    if (same(flow, "row") && same(auto_rows, "auto") && same(auto_columns, "auto"))
        return grid_template_text(value_of);
    if (!same(value_of("grid-template-areas"), "none"))
        return std::nullopt;
    std::string const rows = value_of("grid-template-rows");
    std::string const columns = value_of("grid-template-columns");
    bool const dense = flow.find("dense") != std::string::npos;
    bool const column = flow.find("column") != std::string::npos;
    std::string automatic = std::string("auto-flow") + (dense ? " dense" : "");
    if (!column && same(rows, "none") && same(auto_columns, "auto")) {
        if (!same(auto_rows, "auto"))
            automatic += " " + auto_rows;
        return automatic + " / " + columns;
    }
    if (column && same(columns, "none") && same(auto_rows, "auto")) {
        if (!same(auto_columns, "auto"))
            automatic += " " + auto_columns;
        return rows + " / " + automatic;
    }
    return std::nullopt;
}

std::optional<std::string> transition_text(Read const& value_of)
{
    std::vector<std::string> const properties = list_items(value_of("transition-property"));
    std::vector<std::string> const durations = list_items(value_of("transition-duration"));
    std::vector<std::string> const easings = list_items(value_of("transition-timing-function"));
    std::vector<std::string> const delays = list_items(value_of("transition-delay"));
    std::vector<std::string> const behaviors = list_items(value_of("transition-behavior"));
    std::size_t const count = properties.size();
    if (durations.size() != count || easings.size() != count || delays.size() != count || behaviors.size() != count)
        return std::nullopt;
    std::string out;
    for (std::size_t i = 0; i < count; ++i) {
        std::string item;
        auto const add = [&](std::string const& part) {
            if (!item.empty())
                item += ' ';
            item += part;
        };
        bool const delayed = !same(delays[i], "0s");
        if (!same(properties[i], "all"))
            add(properties[i]);
        if (!same(durations[i], "0s") || delayed)
            add(durations[i]);
        if (!same(easings[i], "ease"))
            add(easings[i]);
        if (delayed)
            add(delays[i]);
        if (!same(behaviors[i], "normal"))
            add(behaviors[i]);
        if (item.empty())
            item = "all";
        if (i != 0)
            out += ", ";
        out += item;
    }
    return out;
}

}

std::optional<std::vector<css::Declaration>> expand_shorthand(css::Declaration const& declaration)
{
    std::vector<std::string_view> const* const names = css::shorthand_longhands(declaration.name);
    if (!names)
        return std::nullopt;
    Values const words = words_of(declaration.value);
    if (words.empty())
        return std::nullopt;
    std::vector<css::Declaration> longhands;
    auto const all = [&](Values const& value) {
        for (std::string_view const name : *names)
            longhands.push_back({ std::string(name), value, declaration.important });
        return longhands;
    };
    if (waits(declaration.value))
        return all({});
    if (words.size() == 1 && is_wide(words[0]))
        return all(one(words[0]));
    for (Value const& word : words) {
        if (is_wide(word))
            return std::nullopt;
    }
    Shared out;
    if (!share(out, declaration.name, declaration.value, words))
        return std::nullopt;
    for (std::string_view const name : *names) {
        auto const found = std::find_if(out.parts.rbegin(), out.parts.rend(), [&](auto const& part) { return part.first == name; });
        if (found == out.parts.rend() || found->second.empty())
            return std::nullopt;
        longhands.push_back({ std::string(name), found->second, declaration.important });
    }
    return longhands;
}

std::optional<std::string> shorthand_text(std::string_view shorthand, Read const& value_of)
{
    std::vector<std::string_view> const* const names = css::shorthand_longhands(shorthand);
    if (!names)
        return std::nullopt;
    // A CSS-wide keyword is said by the shorthand only when every longhand
    // holds the same one; a longhand waiting on a substitution is said by
    // none.
    std::size_t wide = 0;
    std::string first;
    bool alike = true;
    for (std::size_t i = 0; i < names->size(); ++i) {
        std::string const value = value_of((*names)[i]);
        if (value.empty())
            return std::nullopt;
        wide += is_wide_text(value) ? 1 : 0;
        if (i == 0)
            first = value;
        alike = alike && same(value, first);
    }
    if (wide != 0)
        return wide == names->size() && alike ? std::optional(first) : std::nullopt;

    auto const sides = [&](std::size_t from) {
        return sides_text(value_of((*names)[from]), value_of((*names)[from + 1]), value_of((*names)[from + 2]), value_of((*names)[from + 3]));
    };
    if (is_sides(shorthand))
        return sides(0);
    if (is_pair(shorthand) || shorthand == "contain-intrinsic-size" || shorthand == "place-content" || shorthand == "place-items"
        || shorthand == "place-self") {
        std::string const start = value_of((*names)[0]);
        std::string const end = value_of((*names)[1]);
        return start == end ? start : start + " " + end;
    }
    if (shorthand == "border") {
        // One width, style and color for every side, and no border image.
        for (std::size_t part = 0; part < 12; part += 4) {
            for (std::size_t side = 1; side < 4; ++side) {
                if (value_of((*names)[part + side]) != value_of((*names)[part]))
                    return std::nullopt;
            }
        }
        for (Slot const& slot : border_image_slots) {
            if (!same(value_of(slot.name), slot.initial))
                return std::nullopt;
        }
        return any_order_text(*any_order_of("border-top"), value_of);
    }
    if (shorthand == "border-block" || shorthand == "border-inline") {
        for (std::size_t part = 0; part < 6; part += 2) {
            if (value_of((*names)[part]) != value_of((*names)[part + 1]))
                return std::nullopt;
        }
        return any_order_text(*any_order_of(std::string(shorthand) + "-start"), value_of);
    }
    if (shorthand == "border-radius")
        return border_radius_text(value_of);
    if (shorthand == "border-image")
        return border_image_text(value_of);
    if (shorthand == "background")
        return layers_text(value_of, false, "background");
    if (shorthand == "mask" || shorthand == "-webkit-mask")
        return layers_text(value_of, true, shorthand);
    if (shorthand == "font")
        return font_text(value_of);
    if (shorthand == "font-variant")
        return font_variant_text(value_of);
    if (shorthand == "font-synthesis")
        return font_synthesis_text(value_of);
    if (shorthand == "flex")
        return value_of("flex-grow") + " " + value_of("flex-shrink") + " " + value_of("flex-basis");
    if (shorthand == "grid-row" || shorthand == "grid-column" || shorthand == "grid-area")
        return grid_lines_text(*names, value_of);
    if (shorthand == "grid-template")
        return grid_template_text(value_of);
    if (shorthand == "grid")
        return grid_text(value_of);
    if (shorthand == "transition")
        return transition_text(value_of);
    if (shorthand == "marker") {
        std::string const start = value_of("marker-start");
        return start == value_of("marker-mid") && start == value_of("marker-end") ? std::optional(start) : std::nullopt;
    }
    if (shorthand == "container") {
        std::string const type = value_of("container-type");
        return same(type, "normal") ? value_of("container-name") : value_of("container-name") + " / " + type;
    }
    if (AnyOrder const* const any = any_order_of(shorthand))
        return any_order_text(*any, value_of);
    return std::nullopt;
}

std::vector<std::string_view> const& shorthands_of(std::string_view longhand)
{
    static std::unordered_map<std::string_view, std::vector<std::string_view>> const owners = [] {
        std::unordered_map<std::string_view, std::vector<std::string_view>> made;
        std::vector<std::string_view> names = css::shorthand_names();
        std::stable_sort(names.begin(), names.end(), [](std::string_view a, std::string_view b) {
            std::size_t const na = css::shorthand_longhands(a)->size();
            std::size_t const nb = css::shorthand_longhands(b)->size();
            return na != nb ? na > nb : a < b;
        });
        for (std::string_view const name : names) {
            for (std::string_view const part : *css::shorthand_longhands(name))
                made[part].push_back(name);
        }
        return made;
    }();
    static std::vector<std::string_view> const none;
    auto const found = owners.find(longhand);
    return found == owners.end() ? none : found->second;
}

}
