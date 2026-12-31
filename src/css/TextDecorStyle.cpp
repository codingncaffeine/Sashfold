#include "css/TextDecorStyle.h"

#include "core/Ascii.h"
#include "core/Unicode.h"
#include "css/ComputedStyle.h"
#include "css/FontFeatures.h"
#include "css/Parser.h"
#include "text/CharacterProperties.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <utility>

namespace sashfold::css {

namespace {

using S = ComputedStyle;
using Values = std::vector<ComponentValue const*>;
using Shape = EmphasisMark::Shape;

bool is_word(ComponentValue const* value, std::string_view word)
{
    return value->is_token(Token::Type::Ident) && ascii_ci_equals(value->token().value, word);
}

// Which of a list of keywords a value is, or the list's length for none.
template<std::size_t N>
std::size_t word_among(ComponentValue const* value, std::string_view const (&words)[N])
{
    return static_cast<std::size_t>(
        std::find_if(std::begin(words), std::end(words), [&](std::string_view word) { return is_word(value, word); }) - std::begin(words));
}

constexpr std::string_view shape_words[] = { "", "dot", "circle", "double-circle", "triangle", "sesame" };
constexpr std::string_view align_words[] = { "space-around", "start", "center", "space-between" };
constexpr std::string_view merge_words[] = { "separate", "merge", "auto" };

// text-emphasis-style: none | [ [ filled | open ] || <shape> ] | <string>.
// The outer optional is whether the values are one.
std::optional<std::shared_ptr<EmphasisMark const>> read_mark(Values const& values)
{
    if (values.empty() || values.size() > 2)
        return std::nullopt;
    if (values.size() == 1 && is_word(values[0], "none"))
        return std::shared_ptr<EmphasisMark const>();
    if (values.size() == 1 && values[0]->is_token(Token::Type::String))
        return std::make_shared<EmphasisMark const>(EmphasisMark { Shape::String, false, std::string(values[0]->token().value) });
    EmphasisMark mark;
    bool fill = false;
    for (ComponentValue const* const value : values) {
        bool const open = is_word(value, "open");
        if (open || is_word(value, "filled")) {
            if (fill)
                return std::nullopt;
            fill = true;
            mark.open = open;
            continue;
        }
        std::size_t const shape = word_among(value, shape_words);
        if (shape == 0 || shape == std::size(shape_words) || mark.shape != Shape::Auto)
            return std::nullopt;
        mark.shape = static_cast<Shape>(shape);
    }
    return std::make_shared<EmphasisMark const>(std::move(mark));
}

// The shape a mark has in a writing mode (§3.1).
Shape shape_in(EmphasisMark const& mark, WritingMode mode)
{
    if (mark.shape != Shape::Auto)
        return mark.shape;
    return mode == WritingMode::VerticalRl || mode == WritingMode::VerticalLr ? Shape::Sesame : Shape::Circle;
}

std::string mark_text(S const& style, bool specified)
{
    if (!style.text_emphasis)
        return "none";
    EmphasisMark const& mark = *style.text_emphasis;
    if (mark.shape == Shape::String)
        return css_string_text(mark.text);
    // `filled` goes without saying beside a shape; alone it is all there is.
    if (specified && mark.shape == Shape::Auto)
        return mark.open ? "open" : "filled";
    return (mark.open ? "open " : "") + std::string(shape_words[static_cast<std::size_t>(shape_in(mark, style.writing_mode))]);
}

std::optional<std::uint8_t> read_mark_position(Values const& values)
{
    if (values.size() == 1 && is_word(values[0], "auto"))
        return std::uint8_t { 0 };
    std::uint8_t position = 0;
    bool side = false;
    for (ComponentValue const* const value : values) {
        bool const over = is_word(value, "over");
        if (over || is_word(value, "under")) {
            if (position & (EmphasisPosition::Over | EmphasisPosition::Under))
                return std::nullopt;
            position |= over ? EmphasisPosition::Over : EmphasisPosition::Under;
            continue;
        }
        bool const left = is_word(value, "left");
        if (side || (!left && !is_word(value, "right")))
            return std::nullopt;
        side = true;
        position |= left ? EmphasisPosition::Left : std::uint8_t { 0 };
    }
    if (!(position & (EmphasisPosition::Over | EmphasisPosition::Under)))
        return std::nullopt;
    return position;
}

std::optional<RubyPosition> read_ruby_position(Values const& values)
{
    if (values.size() == 1 && is_word(values[0], "inter-character"))
        return RubyPosition::InterCharacter;
    if (values.empty() || values.size() > 2)
        return std::nullopt;
    bool alternate = false;
    bool over = false;
    bool under = false;
    for (ComponentValue const* const value : values) {
        bool& seen = is_word(value, "alternate") ? alternate : is_word(value, "over") ? over : under;
        if (seen || (&seen == &under && !is_word(value, "under")))
            return std::nullopt;
        seen = true;
    }
    if (over && under)
        return std::nullopt;
    if (alternate)
        return under ? RubyPosition::AlternateUnder : RubyPosition::Alternate;
    return under ? RubyPosition::Under : RubyPosition::Over;
}

}

std::u32string emphasis_mark_text(ComputedStyle const& style)
{
    if (!style.text_emphasis)
        return {};
    EmphasisMark const& mark = *style.text_emphasis;
    if (mark.shape == Shape::String) {
        // One character of it, with what combines with that (§3.1).
        std::u32string const text = decode_utf8(mark.text);
        std::size_t end = std::min<std::size_t>(text.size(), 1);
        while (end < text.size() && (text::is_mark_category(text::general_category(text[end])) || text[end] == 0x200D || text[end - 1] == 0x200D))
            ++end;
        return text.substr(0, end);
    }
    static constexpr char32_t filled[] = { 0, 0x2022, 0x25CF, 0x25C9, 0x25B2, 0xFE45 };
    static constexpr char32_t open[] = { 0, 0x25E6, 0x25CB, 0x25CE, 0x25B3, 0xFE46 };
    auto const shape = static_cast<std::size_t>(shape_in(mark, style.writing_mode));
    return std::u32string(1, mark.open ? open[shape] : filled[shape]);
}

bool emphasis_over(ComputedStyle const& style)
{
    std::uint8_t const position = style.text_emphasis_position;
    if (position == 0) {
        // Under in Chinese, over in everything else (§3.4).
        // Down a page they are on the right in every language.
        if (!is_vertical(style.writing_mode))
            return !style.language_is("zh");
    }
    // Down a page the marks go to the right or the left of the line, and in
    // sideways-lr, whose over side is its left, that is the other way about.
    if (is_vertical(style.writing_mode))
        return ((position & EmphasisPosition::Left) != 0) == (style.writing_mode == WritingMode::SidewaysLr);
    return (position & EmphasisPosition::Over) != 0;
}

bool takes_emphasis(char32_t c)
{
    // The punctuation that is marked all the same: signs read as words, and
    // their small and fullwidth forms.
    static constexpr char32_t signs[] = { 0x23, 0x25, 0x26, 0x40, 0xA7, 0xB6, 0x609, 0x60A, 0x66A, 0x2030, 0x2031, 0x204A, 0x204B, 0x2053,
        0x303D, 0xFE5F, 0xFE60, 0xFE6A, 0xFE6B, 0xFF03, 0xFF05, 0xFF06, 0xFF20 };
    if (std::find(std::begin(signs), std::end(signs), c) != std::end(signs))
        return true;
    using C = text::GeneralCategory;
    switch (text::general_category(c)) {
    case C::Cc:
    case C::Cf:
    case C::Cn:
    case C::Cs:
    case C::Pc:
    case C::Pd:
    case C::Pe:
    case C::Pf:
    case C::Pi:
    case C::Po:
    case C::Ps:
    case C::Zl:
    case C::Zp:
    case C::Zs:
        return false;
    default:
        return true;
    }
}

bool apply_text_decor_property(ComputedStyle& style, std::string_view name, Values const& values, DecorLengthReader const& length,
    DecorColorReader const& color)
{
    if (name == "text-emphasis-style") {
        if (auto mark = read_mark(values))
            style.text_emphasis = std::move(*mark);
        return true;
    }
    if (name == "text-emphasis-color") {
        if (values.size() == 1)
            color(*values[0], style);
        return true;
    }
    if (name == "text-emphasis") {
        // <style> || <color>; what is left out goes back to its initial value.
        S read;
        read.color = style.color;
        Values words;
        bool colored = false;
        std::size_t color_at = 0;
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (!colored && color(*values[i], read)) {
                colored = true;
                color_at = i;
            } else {
                words.push_back(values[i]);
            }
        }
        // The words of the style stand together.
        if (values.empty() || (colored && words.size() == 2 && color_at == 1))
            return true;
        std::shared_ptr<EmphasisMark const> mark;
        if (!words.empty()) {
            auto parsed = read_mark(words);
            if (!parsed)
                return true;
            mark = std::move(*parsed);
        }
        style.text_emphasis = std::move(mark);
        style.text_emphasis_color = read.text_emphasis_color;
        return true;
    }
    if (name == "text-emphasis-position") {
        if (std::optional<std::uint8_t> const position = read_mark_position(values))
            style.text_emphasis_position = *position;
        return true;
    }
    if (name == "text-decoration-skip-spaces") {
        // none | all | [ start || end ]
        std::uint8_t skip = 0;
        for (ComponentValue const* const value : values) {
            std::uint8_t const bit = is_word(value, "start") ? SkipSpaces::Start
                : is_word(value, "end")                      ? SkipSpaces::End
                : values.size() == 1 && is_word(value, "all") ? SkipSpaces::All
                                                              : std::uint8_t { 0 };
            if ((bit == 0 && (values.size() != 1 || !is_word(value, "none"))) || (skip & bit))
                return true;
            skip |= bit;
        }
        if (!values.empty())
            style.text_decoration_skip_spaces = skip;
        return true;
    }
    if (name == "text-decoration-inset") {
        // auto | <length-percentage>{1,2}
        if (values.size() == 1 && is_word(values[0], "auto")) {
            style.text_decoration_inset = std::make_shared<DecorationInset const>(DecorationInset { true, {}, {} });
            return true;
        }
        if (values.empty() || values.size() > 2)
            return true;
        std::optional<LengthPercent> const start = length(*values[0]);
        std::optional<LengthPercent> const end = values.size() == 2 ? length(*values[1]) : start;
        if (!start || !end)
            return true;
        DecorationInset const inset { false, *start, *end };
        style.text_decoration_inset = inset == DecorationInset {} ? nullptr : std::make_shared<DecorationInset const>(inset);
        return true;
    }
    if (name == "ruby-align") {
        std::size_t const word = values.size() == 1 ? word_among(values[0], align_words) : std::size(align_words);
        if (word < std::size(align_words))
            style.ruby_align = static_cast<RubyAlign>(word);
        return true;
    }
    if (name == "ruby-merge") {
        std::size_t const word = values.size() == 1 ? word_among(values[0], merge_words) : std::size(merge_words);
        if (word < std::size(merge_words))
            style.ruby_merge = static_cast<RubyMerge>(word);
        return true;
    }
    if (name == "ruby-overhang") {
        // `none` is an older name of `spaces`.
        if (values.size() == 1 && is_word(values[0], "auto"))
            style.ruby_overhang = RubyOverhang::Auto;
        else if (values.size() == 1 && (is_word(values[0], "spaces") || is_word(values[0], "none")))
            style.ruby_overhang = RubyOverhang::Spaces;
        return true;
    }
    if (name == "ruby-position") {
        if (std::optional<RubyPosition> const position = read_ruby_position(values))
            style.ruby_position = *position;
        return true;
    }
    return false;
}

std::optional<std::string> text_decor_property_text(ComputedStyle const& style, std::string_view name, bool specified,
    std::function<std::string(LengthPercent const&)> const& length_text)
{
    if (name == "text-emphasis-style")
        return mark_text(style, specified);
    if (name == "text-emphasis-position") {
        std::uint8_t const p = style.text_emphasis_position;
        if (p == 0)
            return "auto";
        return std::string((p & EmphasisPosition::Over) ? "over" : "under") + ((p & EmphasisPosition::Left) ? " left" : "");
    }
    if (name == "text-decoration-skip-spaces") {
        static constexpr std::string_view words[] = { "none", "start", "end", "start end", "all" };
        return std::string(words[std::min<std::size_t>(style.text_decoration_skip_spaces, 4)]);
    }
    if (name == "text-decoration-inset") {
        DecorationInset const inset = style.text_decoration_inset ? *style.text_decoration_inset : DecorationInset {};
        if (inset.automatic)
            return "auto";
        return length_text(inset.start) + (inset.start == inset.end ? "" : " " + length_text(inset.end));
    }
    if (name == "ruby-align")
        return std::string(align_words[static_cast<std::size_t>(style.ruby_align)]);
    if (name == "ruby-merge")
        return std::string(merge_words[static_cast<std::size_t>(style.ruby_merge)]);
    if (name == "ruby-overhang")
        return style.ruby_overhang == RubyOverhang::Auto ? "auto" : "spaces";
    if (name == "ruby-position") {
        static constexpr std::string_view words[] = { "alternate", "alternate under", "over", "under", "inter-character" };
        return std::string(words[static_cast<std::size_t>(style.ruby_position)]);
    }
    return std::nullopt;
}

std::vector<TextDecorPropertyCopy> const& text_decor_property_copies()
{
    static constexpr auto copy_mark = [](S& to, S const& from) { to.text_emphasis = from.text_emphasis; };
    static constexpr auto copy_color = [](S& to, S const& from) { to.text_emphasis_color = from.text_emphasis_color; };
    static constexpr auto copy_position = [](S& to, S const& from) { to.text_emphasis_position = from.text_emphasis_position; };
    static constexpr auto copy_emphasis = [](S& to, S const& from) {
        to.text_emphasis = from.text_emphasis;
        to.text_emphasis_color = from.text_emphasis_color;
    };
    static std::vector<TextDecorPropertyCopy> const table = {
        { "text-emphasis", true, copy_emphasis },
        { "text-emphasis-style", true, copy_mark },
        { "text-emphasis-color", true, copy_color },
        { "text-emphasis-position", true, copy_position },
        { "text-decoration-skip-spaces", true,
            [](S& to, S const& from) { to.text_decoration_skip_spaces = from.text_decoration_skip_spaces; } },
        { "text-decoration-inset", false, [](S& to, S const& from) { to.text_decoration_inset = from.text_decoration_inset; } },
        { "ruby-align", true, [](S& to, S const& from) { to.ruby_align = from.ruby_align; } },
        { "ruby-merge", true, [](S& to, S const& from) { to.ruby_merge = from.ruby_merge; } },
        { "ruby-overhang", true, [](S& to, S const& from) { to.ruby_overhang = from.ruby_overhang; } },
        { "ruby-position", true, [](S& to, S const& from) { to.ruby_position = from.ruby_position; } },
    };
    return table;
}

}
