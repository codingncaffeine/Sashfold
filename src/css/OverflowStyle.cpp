#include "css/OverflowStyle.h"

#include "core/Ascii.h"
#include "css/ComputedStyle.h"
#include "css/Parser.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace sashfold::css {

namespace {

using O = OverflowStyle;
using Values = std::vector<ComponentValue const*>;

bool is_word(ComponentValue const* value, std::string_view word)
{
    return value->is_token(Token::Type::Ident) && ascii_ci_equals(value->token().value, word);
}

// A string as CSSOM serializes one (§2.1).
std::string string_text(std::string_view text)
{
    std::string out = "\"";
    for (char const c : text) {
        unsigned char const byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (byte < 0x20 || byte == 0x7F) {
            static constexpr char hex[] = "0123456789abcdef";
            out += '\\';
            if (byte >= 0x10)
                out += hex[byte >> 4];
            out += hex[byte & 15];
            out += ' ';
        } else {
            out += c;
        }
    }
    return out + "\"";
}

// <integer [1,∞]>, kept to what an int holds.
std::optional<int> count_of(ComponentValue const* value)
{
    if (!value->is_token(Token::Type::Number))
        return std::nullopt;
    double const number = value->token().numeric_value;
    if (number < 1 || number != std::trunc(number))
        return std::nullopt;
    return static_cast<int>(std::min(number, 1.0e9));
}

struct Lines {
    int count = 0;
    bool automatic = false;
};

// <integer> || auto; whether the value was part of it.
bool take_lines(ComponentValue const* value, Lines& lines)
{
    if (is_word(value, "auto")) {
        if (lines.automatic)
            return false;
        lines.automatic = true;
        return true;
    }
    std::optional<int> const count = count_of(value);
    if (!count || lines.count != 0)
        return false;
    lines.count = *count;
    return true;
}

// <'block-ellipsis'>: whether the value is one, and what it is (null for
// no-ellipsis).
bool read_ellipsis(ComponentValue const* value, std::shared_ptr<BlockEllipsis const>& out)
{
    if (is_word(value, "no-ellipsis")) {
        out = nullptr;
        return true;
    }
    if (is_word(value, "ellipsis")) {
        static std::shared_ptr<BlockEllipsis const> const automatic = std::make_shared<BlockEllipsis const>();
        out = automatic;
        return true;
    }
    if (value->is_token(Token::Type::String)) {
        out = std::make_shared<BlockEllipsis const>(BlockEllipsis { false, value->token().value });
        return true;
    }
    return false;
}

std::string ellipsis_text(std::shared_ptr<BlockEllipsis const> const& ellipsis)
{
    return !ellipsis ? "no-ellipsis" : ellipsis->automatic ? "ellipsis" : string_text(ellipsis->text);
}

std::string lines_text(O const& o)
{
    if (o.max_lines == 0)
        return "auto";
    return std::to_string(o.max_lines) + (o.max_lines_auto ? " auto" : "");
}

std::optional<LineEnd> read_line_end(ComponentValue const* value, OverflowLengthReader const& length)
{
    if (is_word(value, "clip"))
        return LineEnd {};
    if (is_word(value, "ellipsis"))
        return LineEnd { LineEnd::Kind::Ellipsis };
    if (is_word(value, "fade"))
        return LineEnd { LineEnd::Kind::Fade };
    if (value->is_token(Token::Type::String))
        return LineEnd { LineEnd::Kind::String, value->token().value };
    if (value->is_function() && ascii_ci_equals(value->function().name, "fade")) {
        LineEnd end { LineEnd::Kind::Fade };
        for (ComponentValue const& argument : value->function().values) {
            if (argument.is_token(Token::Type::Whitespace))
                continue;
            if (end.fade)
                return std::nullopt;
            end.fade = length(argument, true);
            if (!end.fade)
                return std::nullopt;
        }
        return end;
    }
    return std::nullopt;
}

std::string line_end_text(LineEnd const& end, std::function<std::string(LengthPercent const&)> const& length_text)
{
    switch (end.kind) {
    case LineEnd::Kind::Clip:
        break;
    case LineEnd::Kind::Ellipsis:
        return "ellipsis";
    case LineEnd::Kind::String:
        return string_text(end.text);
    case LineEnd::Kind::Fade:
        return end.fade ? "fade(" + length_text(*end.fade) + ")" : "fade";
    }
    return "clip";
}

constexpr std::string_view sides[] = { "top", "right", "bottom", "left" };

std::string clip_margin_text(O::ClipMargin const& margin, std::function<std::string(LengthPercent const&)> const& length_text)
{
    std::string const offset = length_text(LengthPercent::px(margin.offset));
    if (margin.box == O::ClipBox::Padding)
        return offset;
    std::string const box = margin.box == O::ClipBox::Border ? "border-box" : "content-box";
    return margin.offset == 0 ? box : box + " " + offset;
}

template<std::size_t Side>
void copy_clip_margin(ComputedStyle& to, ComputedStyle const& from)
{
    edit_overflow_style(to, [&](O& o) { o.clip_margin[Side] = overflow_style_of(from).clip_margin[Side]; });
}

void copy_clamp(ComputedStyle& to, ComputedStyle const& from)
{
    edit_overflow_style(to, [&](O& o) {
        O const& other = overflow_style_of(from);
        o.max_lines = other.max_lines;
        o.max_lines_auto = other.max_lines_auto;
        o.continues = other.continues;
    });
    to.block_ellipsis = from.block_ellipsis;
}

}

OverflowStyle const& overflow_style_of(ComputedStyle const& style)
{
    static OverflowStyle const initial;
    return style.overflowing ? *style.overflowing : initial;
}

void edit_overflow_style(ComputedStyle& style, std::function<void(OverflowStyle&)> const& change)
{
    static OverflowStyle const initial;
    OverflowStyle next = overflow_style_of(style);
    change(next);
    style.overflowing = next == initial ? nullptr : std::make_shared<OverflowStyle const>(std::move(next));
}

bool clamps_lines(ComputedStyle const& style)
{
    if (!style.overflowing || !is_block_container_display(style.display) || style.multicol())
        return false;
    return style.overflowing->continues == O::Continue::Collapse
        || (style.overflowing->continues == O::Continue::WebkitLegacy && style.webkit_box && style.webkit_box_vertical);
}

std::array<LineEnd const*, 2> line_ends_of(ComputedStyle const& style)
{
    return line_ends_of(style, style.direction == Direction::Rtl);
}

std::array<LineEnd const*, 2> line_ends_of(ComputedStyle const& style, bool rtl)
{
    static LineEnd const clip;
    OverflowStyle const& o = overflow_style_of(style);
    if (o.two_line_ends)
        return { &o.line_ends[0], &o.line_ends[1] };
    if (rtl)
        return { &o.line_ends[0], &clip };
    return { &clip, &o.line_ends[0] };
}

bool apply_overflow_property(ComputedStyle& style, std::string_view name, Values const& values, OverflowLengthReader const& length)
{
    if (name == "text-overflow") {
        if (values.empty() || values.size() > 2)
            return true;
        std::array<LineEnd, 2> ends {};
        for (std::size_t i = 0; i < values.size(); ++i) {
            std::optional<LineEnd> end = read_line_end(values[i], length);
            if (!end)
                return true;
            ends[i] = std::move(*end);
        }
        edit_overflow_style(style, [&](O& o) {
            o.line_ends = ends;
            o.two_line_ends = values.size() == 2;
        });
        return true;
    }
    if (name == "block-ellipsis") {
        std::shared_ptr<BlockEllipsis const> ellipsis;
        if (values.size() == 1 && read_ellipsis(values[0], ellipsis))
            style.block_ellipsis = std::move(ellipsis);
        return true;
    }
    if (name == "max-lines") {
        Lines lines;
        if (values.empty() || !std::all_of(values.begin(), values.end(), [&](ComponentValue const* value) { return take_lines(value, lines); }))
            return true;
        edit_overflow_style(style, [&](O& o) {
            o.max_lines = lines.count;
            o.max_lines_auto = lines.automatic;
        });
        return true;
    }
    if (name == "continue") {
        if (values.size() != 1)
            return true;
        for (auto const& [word, meaning] : { std::pair { "normal", O::Continue::Normal }, std::pair { "collapse", O::Continue::Collapse },
                 std::pair { "-webkit-legacy", O::Continue::WebkitLegacy }, std::pair { "discard", O::Continue::Discard } }) {
            if (is_word(values[0], word))
                edit_overflow_style(style, [&](O& o) { o.continues = meaning; });
        }
        return true;
    }
    if (name == "line-clamp" || name == "-webkit-line-clamp") {
        bool const webkit = name == "-webkit-line-clamp";
        O::Continue continues = webkit ? O::Continue::WebkitLegacy : O::Continue::Collapse;
        Lines lines;
        std::shared_ptr<BlockEllipsis const> ellipsis;
        bool ellipsis_given = false;
        if (values.size() == 1 && is_word(values[0], "none")) {
            continues = O::Continue::Normal;
            lines.automatic = true;
        } else {
            // [ <integer> || auto || <'block-ellipsis'> ] -webkit-legacy?
            std::size_t count = values.size();
            if (!webkit && count > 1 && is_word(values.back(), "-webkit-legacy")) {
                continues = O::Continue::WebkitLegacy;
                --count;
            }
            if (count == 0 || (webkit && (count != 1 || !count_of(values[0]))))
                return true;
            // (<'max-lines'> || <'block-ellipsis'>: the count and `auto` stand
            // side by side.)
            bool lines_ended = false;
            for (std::size_t i = 0; i < count; ++i) {
                if (!lines_ended && take_lines(values[i], lines))
                    continue;
                lines_ended = lines.count != 0 || lines.automatic;
                if (ellipsis_given || !read_ellipsis(values[i], ellipsis))
                    return true;
                ellipsis_given = true;
            }
            if (!ellipsis_given) {
                static std::shared_ptr<BlockEllipsis const> const automatic = std::make_shared<BlockEllipsis const>();
                ellipsis = automatic;
            }
            if (lines.count == 0)
                lines.automatic = true;
        }
        style.block_ellipsis = std::move(ellipsis);
        edit_overflow_style(style, [&](O& o) {
            o.max_lines = lines.count;
            o.max_lines_auto = lines.automatic;
            o.continues = continues;
        });
        return true;
    }
    if (name.starts_with("overflow-clip-margin")) {
        std::string_view const rest = name.substr(20);
        std::size_t which = 4;
        if (!rest.empty()) {
            which = static_cast<std::size_t>(std::find(std::begin(sides), std::end(sides), rest.substr(1)) - std::begin(sides));
            if (which == 4)
                return false;
        }
        std::optional<O::ClipBox> box;
        std::optional<float> offset;
        if (values.empty() || values.size() > 2)
            return true;
        for (ComponentValue const* value : values) {
            std::optional<O::ClipBox> named;
            for (auto const& [word, meaning] : { std::pair { "padding-box", O::ClipBox::Padding }, std::pair { "border-box", O::ClipBox::Border },
                     std::pair { "content-box", O::ClipBox::Content } }) {
                if (is_word(value, word))
                    named = meaning;
            }
            if (named) {
                if (box)
                    return true;
                box = named;
                continue;
            }
            std::optional<LengthPercent> const read = length(*value, false);
            if (offset || !read || read->kind != LengthPercent::Kind::Px)
                return true;
            offset = read->value;
        }
        O::ClipMargin const margin { box.value_or(O::ClipBox::Padding), offset.value_or(0.0f) };
        edit_overflow_style(style, [&](O& o) {
            for (std::size_t i = 0; i < 4; ++i) {
                if (which == 4 || which == i)
                    o.clip_margin[i] = margin;
            }
        });
        return true;
    }
    if (name == "scroll-marker-group") {
        if (values.empty() || values.size() > 2)
            return true;
        O::MarkerGroup const group = is_word(values[0], "before") ? O::MarkerGroup::Before
            : is_word(values[0], "after")                         ? O::MarkerGroup::After
                                                                  : O::MarkerGroup::None;
        if (group == O::MarkerGroup::None && (values.size() != 1 || !is_word(values[0], "none")))
            return true;
        bool const tabs = values.size() == 2 && is_word(values[1], "tabs");
        if (values.size() == 2 && !tabs && !is_word(values[1], "links"))
            return true;
        edit_overflow_style(style, [&](O& o) {
            o.marker_group = group;
            o.marker_tabs = tabs;
            o.marker_mode_written = values.size() == 2;
        });
        return true;
    }
    if (name == "scrollbar-gutter") {
        // auto | stable && both-edges?
        bool automatic = false;
        bool stable = false;
        bool both = false;
        for (ComponentValue const* const value : values) {
            if (!value->is_token(Token::Type::Ident))
                return true;
            std::string_view const word = value->token().value;
            bool& seen = ascii_ci_equals(word, "auto") ? automatic : ascii_ci_equals(word, "stable") ? stable : both;
            if (seen || (&seen == &both && !ascii_ci_equals(word, "both-edges")))
                return true;
            seen = true;
        }
        if (automatic ? stable || both : !stable)
            return true;
        edit_overflow_style(style, [&](O& o) { o.gutter = automatic ? O::Gutter::Auto : both ? O::Gutter::StableBothEdges : O::Gutter::Stable; });
        return true;
    }
    if (name == "scroll-target-group" || name == "scroll-axis-lock") {
        bool const target = name == "scroll-target-group";
        if (values.size() != 1 || (!is_word(values[0], "none") && !is_word(values[0], "auto")))
            return true;
        bool const none = is_word(values[0], "none");
        edit_overflow_style(style, [&](O& o) { (target ? o.target_group : o.axis_lock_none) = target ? !none : none; });
        return true;
    }
    return false;
}

std::optional<std::string> overflow_property_text(ComputedStyle const& style, std::string_view name, bool specified,
    std::function<std::string(LengthPercent const&)> const& length_text)
{
    O const& o = overflow_style_of(style);
    if (name == "text-overflow")
        return line_end_text(o.line_ends[0], length_text) + (o.two_line_ends ? " " + line_end_text(o.line_ends[1], length_text) : "");
    if (name == "block-ellipsis")
        return ellipsis_text(style.block_ellipsis);
    if (name == "max-lines")
        return lines_text(o);
    if (name == "continue") {
        static constexpr std::string_view words[] = { "normal", "collapse", "-webkit-legacy", "discard" };
        return std::string(words[static_cast<std::size_t>(o.continues)]);
    }
    if (name == "line-clamp" || name == "-webkit-line-clamp") {
        bool const webkit = name == "-webkit-line-clamp";
        if (o.continues == O::Continue::Normal)
            return o.max_lines == 0 && !style.block_ellipsis ? "none" : "";
        if (o.continues == O::Continue::Discard)
            return "";
        bool const automatic = style.block_ellipsis && style.block_ellipsis->automatic;
        if (webkit)
            return o.continues == O::Continue::WebkitLegacy && o.max_lines > 0 && !o.max_lines_auto && automatic
                ? std::to_string(o.max_lines)
                : std::string();
        return lines_text(o) + (automatic ? "" : " " + ellipsis_text(style.block_ellipsis))
            + (o.continues == O::Continue::WebkitLegacy ? " -webkit-legacy" : "");
    }
    if (name.starts_with("overflow-clip-margin")) {
        std::string_view const rest = name.substr(20);
        if (rest.empty()) {
            bool const alike = o.clip_margin[0] == o.clip_margin[1] && o.clip_margin[0] == o.clip_margin[2] && o.clip_margin[0] == o.clip_margin[3];
            return alike ? clip_margin_text(o.clip_margin[0], length_text) : std::string();
        }
        std::size_t const which = static_cast<std::size_t>(std::find(std::begin(sides), std::end(sides), rest.substr(1)) - std::begin(sides));
        return which < 4 ? std::optional(clip_margin_text(o.clip_margin[which], length_text)) : std::nullopt;
    }
    if (name == "scroll-marker-group") {
        if (o.marker_group == O::MarkerGroup::None)
            return "none";
        std::string const where = o.marker_group == O::MarkerGroup::Before ? "before" : "after";
        return specified && !o.marker_mode_written ? where : where + (o.marker_tabs ? " tabs" : " links");
    }
    if (name == "scroll-target-group")
        return o.target_group ? "auto" : "none";
    if (name == "scrollbar-gutter")
        return o.gutter == O::Gutter::Auto ? "auto" : o.gutter == O::Gutter::Stable ? "stable" : "stable both-edges";
    if (name == "scroll-axis-lock")
        return o.axis_lock_none ? "none" : "auto";
    return std::nullopt;
}

std::vector<OverflowPropertyCopy> const& overflow_property_copies()
{
    using S = ComputedStyle;
    static std::vector<OverflowPropertyCopy> const table = {
        { "text-overflow", false,
            [](S& to, S const& from) {
                edit_overflow_style(to, [&](O& o) {
                    o.line_ends = overflow_style_of(from).line_ends;
                    o.two_line_ends = overflow_style_of(from).two_line_ends;
                });
            } },
        { "block-ellipsis", true, [](S& to, S const& from) { to.block_ellipsis = from.block_ellipsis; } },
        { "max-lines", false,
            [](S& to, S const& from) {
                edit_overflow_style(to, [&](O& o) {
                    o.max_lines = overflow_style_of(from).max_lines;
                    o.max_lines_auto = overflow_style_of(from).max_lines_auto;
                });
            } },
        { "continue", false, [](S& to, S const& from) { edit_overflow_style(to, [&](O& o) { o.continues = overflow_style_of(from).continues; }); } },
        { "line-clamp", false, &copy_clamp },
        { "-webkit-line-clamp", false, &copy_clamp },
        { "overflow-clip-margin-top", false, &copy_clip_margin<0> },
        { "overflow-clip-margin-right", false, &copy_clip_margin<1> },
        { "overflow-clip-margin-bottom", false, &copy_clip_margin<2> },
        { "overflow-clip-margin-left", false, &copy_clip_margin<3> },
        { "overflow-clip-margin", false,
            [](S& to, S const& from) { edit_overflow_style(to, [&](O& o) { o.clip_margin = overflow_style_of(from).clip_margin; }); } },
        { "scroll-marker-group", false,
            [](S& to, S const& from) {
                edit_overflow_style(to, [&](O& o) {
                    O const& other = overflow_style_of(from);
                    o.marker_group = other.marker_group;
                    o.marker_tabs = other.marker_tabs;
                    o.marker_mode_written = other.marker_mode_written;
                });
            } },
        { "scroll-target-group", false,
            [](S& to, S const& from) { edit_overflow_style(to, [&](O& o) { o.target_group = overflow_style_of(from).target_group; }); } },
        { "scrollbar-gutter", false,
            [](S& to, S const& from) { edit_overflow_style(to, [&](O& o) { o.gutter = overflow_style_of(from).gutter; }); } },
        { "scroll-axis-lock", false,
            [](S& to, S const& from) { edit_overflow_style(to, [&](O& o) { o.axis_lock_none = overflow_style_of(from).axis_lock_none; }); } },
    };
    return table;
}

}
