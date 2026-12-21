#include "css/ScrollStyle.h"

#include "core/Ascii.h"
#include "css/ComputedStyle.h"
#include "css/Parser.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <utility>

namespace sashfold::css {

namespace {

using Axis = ScrollStyle::SnapAxis;
using Align = ScrollStyle::SnapAlign;
using Overscroll = ScrollStyle::Overscroll;
using Values = std::vector<ComponentValue const*>;

bool is_word(ComponentValue const* value, std::string_view word)
{
    return value->is_token(Token::Type::Ident) && ascii_ci_equals(value->token().value, word);
}

template<typename T, std::size_t N>
std::optional<T> word_of(ComponentValue const* value, std::pair<std::string_view, T> const (&words)[N])
{
    for (auto const& [word, meaning] : words) {
        if (is_word(value, word))
            return meaning;
    }
    return std::nullopt;
}

template<typename T, std::size_t N>
std::string text_of(T value, std::pair<std::string_view, T> const (&words)[N])
{
    for (auto const& [word, meaning] : words) {
        if (meaning == value)
            return std::string(word);
    }
    return {};
}

constexpr std::pair<std::string_view, Axis> axis_words[] = { { "none", Axis::None }, { "x", Axis::X }, { "y", Axis::Y },
    { "block", Axis::Block }, { "inline", Axis::Inline }, { "both", Axis::Both } };
constexpr std::pair<std::string_view, Align> align_words[]
    = { { "none", Align::None }, { "start", Align::Start }, { "end", Align::End }, { "center", Align::Center } };
constexpr std::pair<std::string_view, Overscroll> overscroll_words[]
    = { { "auto", Overscroll::Auto }, { "contain", Overscroll::Contain }, { "none", Overscroll::None }, { "chain", Overscroll::Chain } };
constexpr std::string_view sides[] = { "top", "right", "bottom", "left" };

// Which side `rest` names, or 4 for none.
std::size_t side_of(std::string_view rest)
{
    return static_cast<std::size_t>(std::find(std::begin(sides), std::end(sides), rest) - std::begin(sides));
}

template<std::size_t Side>
void copy_margin(ComputedStyle& to, ComputedStyle const& from)
{
    edit_scroll_style(to, [&](ScrollStyle& s) { s.margin[Side] = scroll_style_of(from).margin[Side]; });
}

template<std::size_t Side>
void copy_padding(ComputedStyle& to, ComputedStyle const& from)
{
    edit_scroll_style(to, [&](ScrollStyle& s) { s.padding[Side] = scroll_style_of(from).padding[Side]; });
}

}

ScrollStyle const& scroll_style_of(ComputedStyle const& style)
{
    static ScrollStyle const initial;
    return style.scroll ? *style.scroll : initial;
}

namespace {
std::atomic<bool> snapping_asked { false };
}

bool snapping_ever_asked() { return snapping_asked.load(std::memory_order_relaxed); }

void edit_scroll_style(ComputedStyle& style, std::function<void(ScrollStyle&)> const& change)
{
    ScrollStyle next = scroll_style_of(style);
    change(next);
    if (next == ScrollStyle {})
        style.scroll = nullptr;
    else
        style.scroll = std::make_shared<ScrollStyle const>(next);
    if (next.snap_axis != Axis::None)
        snapping_asked.store(true, std::memory_order_relaxed);
}

bool apply_scroll_property(ComputedStyle& style, std::string_view name, std::vector<ComponentValue const*> const& values,
    LengthReader const& length)
{
    if (name.starts_with("scroll-margin") || name.starts_with("scroll-padding")) {
        bool const margin = name.starts_with("scroll-margin");
        std::string_view rest = name.substr(margin ? 13 : 14);
        std::size_t first = 0;
        std::size_t last = 3;
        if (!rest.empty()) {
            first = last = side_of(rest.substr(1));
            if (rest[0] != '-' || first > 3)
                return false;
        }
        if (values.empty() || values.size() > last - first + 1)
            return true;
        std::vector<LengthPercent> read;
        for (ComponentValue const* value : values) {
            std::optional<LengthPercent> const one = length(*value, !margin);
            if (!one || one->is_content_size())
                return true;
            // A margin is a length; a padding is not negative.
            if (margin && one->kind != LengthPercent::Kind::Px)
                return true;
            if (!margin && (one->kind == LengthPercent::Kind::Px || one->kind == LengthPercent::Kind::Percent) && one->value < 0
                && !value->is_function())
                return true;
            read.push_back(*one);
        }
        edit_scroll_style(style, [&](ScrollStyle& s) {
            for (std::size_t side = first; side <= last; ++side) {
                // One to four values: top, right, bottom, left, a missing one its opposite's.
                std::size_t const i = side - first;
                LengthPercent one = i < read.size() ? read[i] : i == 3 && read.size() > 1 ? read[1] : read[0];
                if (margin) {
                    s.margin[side] = one.value;
                } else {
                    if (one.kind == LengthPercent::Kind::Px || one.kind == LengthPercent::Kind::Percent)
                        one.value = std::max(0.0f, one.value);
                    s.padding[side] = one;
                }
            }
        });
        return true;
    }
    if (name == "scroll-snap-type") {
        if (values.empty() || values.size() > 2)
            return true;
        std::optional<Axis> const axis = word_of(values[0], axis_words);
        bool const mandatory = values.size() == 2 && is_word(values[1], "mandatory");
        if (!axis || (values.size() == 2 && (*axis == Axis::None || (!mandatory && !is_word(values[1], "proximity")))))
            return true;
        edit_scroll_style(style, [&](ScrollStyle& s) {
            s.snap_axis = *axis;
            s.snap_mandatory = mandatory;
        });
        return true;
    }
    if (name == "scroll-snap-align") {
        if (values.empty() || values.size() > 2)
            return true;
        std::optional<Align> const block = word_of(values[0], align_words);
        std::optional<Align> const along = word_of(values.back(), align_words);
        if (!block || !along)
            return true;
        edit_scroll_style(style, [&](ScrollStyle& s) {
            s.snap_block = *block;
            s.snap_inline = *along;
        });
        return true;
    }
    if (name == "scroll-snap-stop" || name == "scroll-behavior") {
        bool const stop = name == "scroll-snap-stop";
        if (values.size() != 1)
            return true;
        bool const on = is_word(values[0], stop ? "always" : "smooth");
        if (!on && !is_word(values[0], stop ? "normal" : "auto"))
            return true;
        edit_scroll_style(style, [&](ScrollStyle& s) { (stop ? s.snap_stop_always : s.smooth) = on; });
        return true;
    }
    if (name == "overscroll-behavior" || name == "overscroll-behavior-x" || name == "overscroll-behavior-y") {
        bool const both = name == "overscroll-behavior";
        if (values.empty() || values.size() > (both ? 2u : 1u))
            return true;
        std::optional<Overscroll> const x = word_of(values[0], overscroll_words);
        std::optional<Overscroll> const y = word_of(values.back(), overscroll_words);
        if (!x || !y)
            return true;
        edit_scroll_style(style, [&](ScrollStyle& s) {
            if (name != "overscroll-behavior-y")
                s.overscroll_x = *x;
            if (name != "overscroll-behavior-x")
                s.overscroll_y = *y;
        });
        return true;
    }
    return false;
}

std::optional<std::string> scroll_property_text(ComputedStyle const& style, std::string_view name,
    std::function<std::string(LengthPercent const&)> const& length_text)
{
    ScrollStyle const& s = scroll_style_of(style);
    if (name.starts_with("scroll-margin") || name.starts_with("scroll-padding")) {
        bool const margin = name.starts_with("scroll-margin");
        std::string_view const rest = name.substr(margin ? 13 : 14);
        auto const side = [&](std::size_t i) { return length_text(margin ? LengthPercent::px(s.margin[i]) : s.padding[i]); };
        if (rest.empty()) {
            std::string const all[4] = { side(0), side(1), side(2), side(3) };
            std::size_t const count = all[3] != all[1] ? 4 : all[2] != all[0] ? 3 : all[1] != all[0] ? 2 : 1;
            std::string out = all[0];
            for (std::size_t i = 1; i < count; ++i)
                out += " " + all[i];
            return out;
        }
        std::size_t const which = side_of(rest.substr(1));
        return which < 4 ? std::optional(side(which)) : std::nullopt;
    }
    if (name == "scroll-snap-type")
        return text_of(s.snap_axis, axis_words) + (s.snap_mandatory ? " mandatory" : "");
    if (name == "scroll-snap-align")
        return text_of(s.snap_block, align_words) + (s.snap_inline != s.snap_block ? " " + text_of(s.snap_inline, align_words) : "");
    if (name == "scroll-snap-stop")
        return s.snap_stop_always ? "always" : "normal";
    if (name == "scroll-behavior")
        return s.smooth ? "smooth" : "auto";
    if (name == "overscroll-behavior-x")
        return text_of(s.overscroll_x, overscroll_words);
    if (name == "overscroll-behavior-y")
        return text_of(s.overscroll_y, overscroll_words);
    if (name == "overscroll-behavior")
        return text_of(s.overscroll_x, overscroll_words) + (s.overscroll_y != s.overscroll_x ? " " + text_of(s.overscroll_y, overscroll_words) : "");
    return std::nullopt;
}

std::vector<ScrollPropertyCopy> const& scroll_property_copies()
{
    using S = ComputedStyle;
    static std::vector<ScrollPropertyCopy> const table = {
        { "scroll-margin-top", &copy_margin<0> },
        { "scroll-margin-right", &copy_margin<1> },
        { "scroll-margin-bottom", &copy_margin<2> },
        { "scroll-margin-left", &copy_margin<3> },
        { "scroll-margin", [](S& to, S const& from) { edit_scroll_style(to, [&](ScrollStyle& s) { s.margin = scroll_style_of(from).margin; }); } },
        { "scroll-padding-top", &copy_padding<0> },
        { "scroll-padding-right", &copy_padding<1> },
        { "scroll-padding-bottom", &copy_padding<2> },
        { "scroll-padding-left", &copy_padding<3> },
        { "scroll-padding", [](S& to, S const& from) { edit_scroll_style(to, [&](ScrollStyle& s) { s.padding = scroll_style_of(from).padding; }); } },
        { "scroll-snap-type",
            [](S& to, S const& from) {
                edit_scroll_style(to, [&](ScrollStyle& s) {
                    s.snap_axis = scroll_style_of(from).snap_axis;
                    s.snap_mandatory = scroll_style_of(from).snap_mandatory;
                });
            } },
        { "scroll-snap-align",
            [](S& to, S const& from) {
                edit_scroll_style(to, [&](ScrollStyle& s) {
                    s.snap_block = scroll_style_of(from).snap_block;
                    s.snap_inline = scroll_style_of(from).snap_inline;
                });
            } },
        { "scroll-snap-stop",
            [](S& to, S const& from) { edit_scroll_style(to, [&](ScrollStyle& s) { s.snap_stop_always = scroll_style_of(from).snap_stop_always; }); } },
        { "scroll-behavior", [](S& to, S const& from) { edit_scroll_style(to, [&](ScrollStyle& s) { s.smooth = scroll_style_of(from).smooth; }); } },
        { "overscroll-behavior-x",
            [](S& to, S const& from) { edit_scroll_style(to, [&](ScrollStyle& s) { s.overscroll_x = scroll_style_of(from).overscroll_x; }); } },
        { "overscroll-behavior-y",
            [](S& to, S const& from) { edit_scroll_style(to, [&](ScrollStyle& s) { s.overscroll_y = scroll_style_of(from).overscroll_y; }); } },
        { "overscroll-behavior",
            [](S& to, S const& from) {
                edit_scroll_style(to, [&](ScrollStyle& s) {
                    s.overscroll_x = scroll_style_of(from).overscroll_x;
                    s.overscroll_y = scroll_style_of(from).overscroll_y;
                });
            } },
    };
    return table;
}

}
