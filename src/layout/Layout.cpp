#include "layout/Layout.h"

#include "core/Exif.h"
#include "css/AnchorStyle.h"
#include "css/ShapeOutside.h"
#include "layout/FloatOutline.h"
#include "paint/Effects.h"
#include "paint/Painter.h"
#include "layout/Box.h"
#include "core/Reaper.h"
#include "layout/Columns.h"

#include "core/Ascii.h"
#include "core/Bidi.h"
#include "core/LineBreak.h"
#include "core/Unicode.h"
#include "dom/Dom.h"
#include "layout/GridAlgorithm.h"
#include "layout/RunGlyphs.h"
#include "layout/TableBorders.h"
#include "layout/TableStructure.h"
#include "layout/TableWidths.h"
#include "svg/Svg.h"
#include "text/Face.h"
#include "text/FontManager.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace sashfold::layout {

// Each child of a box, to be changed: a box layout builds copies a child it
// shares with a kept result first (BoxLink::edit).
template <typename Fn>
void edit_children(Box& box, Fn&& fn)
{
    for (BoxLink& child : box.children.links())
        fn(child.edit());
    for (BoxLink& child : box.skipped.links())
        fn(child.edit());
}
template <typename Fn>
void edit_children(Fragment& box, Fn&& fn)
{
    for (Fragment& child : box.children)
        fn(child);
    for (Fragment& child : box.skipped)
        fn(child);
}

void shift_own(FragmentData& fragment, float dx, float dy)
{
    fragment.x += dx;
    fragment.y += dy;
    if (fragment.last_baseline)
        *fragment.last_baseline += dy;
    if (fragment.first_baseline)
        *fragment.first_baseline += dy;
    if (fragment.elision) {
        fragment.elision->left += dx;
        fragment.elision->right += dx;
    }
    for (Fragment::LineBox& line : fragment.lines) {
        line.baseline += dy;
        line.top += dy;
        line.bottom += dy;
    }
    for (TextRun& run : fragment.runs) {
        // A run that has already been turned holds the page's y in `x`
        // and the page's x in `baseline_y`, so it takes the two steps
        // the other way round.
        run.x += run.swapped ? dy : dx;
        run.baseline_y += run.swapped ? dx : dy;
    }
    if (fragment.image) {
        fragment.image->x += dx;
        fragment.image->y += dy;
        if (fragment.image->drawn) {
            fragment.image->drawn->x += dx;
            fragment.image->drawn->y += dy;
        }
    }
    if (fragment.media_controls) {
        fragment.media_controls->x += dx;
        fragment.media_controls->y += dy;
    }
    if (fragment.control) {
        fragment.control->x += dx;
        fragment.control->y += dy;
        if (fragment.control->caret_x)
            *fragment.control->caret_x += dx;
        if (fragment.control->focus_x)
            *fragment.control->focus_x += dx;
        fragment.control->caret_top += dy;
        fragment.control->caret_bottom += dy;
        for (auto* spans : { &fragment.control->selected, &fragment.control->misspelled }) {
            for (Fragment::ControlBox::Span& span : *spans) {
                span.x0 += dx;
                span.x1 += dx;
                span.top += dy;
                span.bottom += dy;
            }
        }
        if (fragment.control->preedit_span) {
            fragment.control->preedit_span->first += dx;
            fragment.control->preedit_span->second += dx;
        }
        for (Fragment::ControlBox::TextLine& text_line : fragment.control->lines) {
            text_line.top += dy;
            text_line.bottom += dy;
            for (float& stop : text_line.stops)
                stop += dx;
        }
    }
    for (Fragment::ColumnRule& rule : fragment.column_rules) {
        rule.x += dx;
        rule.top += dy;
        rule.bottom += dy;
    }
}

namespace {

using css::ComputedStyle;
using css::Display;
using css::LengthPercent;
using css::WhiteSpace;

// How far over its room content may be and still fit it: the layout unit of
// the engines that count in 1/64 px. Widths here are floats, and a width
// that went through a sum and a difference comes back a hair off.
constexpr float fit_slack = 1.0f / 64.0f;

float resolve(LengthPercent const& length, float percent_base)
{
    switch (length.kind) {
    case LengthPercent::Kind::Auto: return 0;
    case LengthPercent::Kind::Px: return length.value;
    case LengthPercent::Kind::Percent: return percent_base * length.value / 100.0f;
    case LengthPercent::Kind::Calc: return length.value + percent_base * length.percent / 100.0f;
    case LengthPercent::Kind::Math: return css::resolve_expression(length.expression, percent_base);
    // A content keyword has no length in it: the sites that can size a box
    // from its own content read it before they ever get here, and the rest
    // treat it as auto (see LengthPercent::is_auto).
    case LengthPercent::Kind::MinContent:
    case LengthPercent::Kind::MaxContent:
    case LengthPercent::Kind::FitContent: return 0;
    }
    return 0;
}

bool is_block_level(ComputedStyle const& style)
{
    return css::is_block_level_display(style.display);
}

bool is_floating(ComputedStyle const& style)
{
    return style.floating != css::Float::None;
}

// display: contents (CSS Display 3 §2.5): no box of its own. Its ::before,
// children and ::after stand in its place among its parent's children, so
// every walk over children meets it before asking about floats or
// positioning, which apply only to boxes.
bool is_contents(ComputedStyle const& style)
{
    return style.display == Display::Contents;
}

// An inline-level box laid out inside as a block would be — inline-block,
// inline-flex, inline-grid: one atomic box on its line, shrink-to-fit
// wide, its baseline the line's.
bool is_atomic_inline(ComputedStyle const& style)
{
    return style.display == Display::InlineBlock || style.display == Display::InlineFlex
        || style.display == Display::InlineGrid || style.display == Display::InlineTable;
}

bool is_flex_container(ComputedStyle const& style)
{
    return style.display == Display::Flex || style.display == Display::InlineFlex;
}

bool is_grid_container(ComputedStyle const& style)
{
    return style.display == Display::Grid || style.display == Display::InlineGrid;
}

// Whether a box's contents form their own block formatting context: its
// floats stay inside it, and its own box keeps clear of floats outside.
bool establishes_bfc(ComputedStyle const& style)
{
    return is_floating(style) || style.display == Display::FlowRoot
        || style.display == Display::Flex || style.display == Display::Grid
        || style.display == Display::Table || is_atomic_inline(style)
        || style.overflow != css::Overflow::Visible
        || (style.multicol() && (style.display == Display::Block || style.display == Display::ListItem))
        // css-align-3 §5.1.1: a block container whose align-content is not
        // normal establishes an independent formatting context.
        || (css::is_block_container_display(style.display) && style.align_content_word.keyword != css::AlignmentKeyword::Normal)
        || (style.used_contain() & (ComputedStyle::contain_layout | ComputedStyle::contain_paint)) != 0
        // css-conditional-5 §6.1: a size container, of both axes or of the
        // inline one, establishes an independent formatting context.
        || (style.container_type & (ComputedStyle::container_size | ComputedStyle::container_inline_size)) != 0;
}

// A control drawn whole, from what it holds, with nothing inside it laid
// out: every control but a <button>, which is a box like any other.
bool drawn_whole(dom::Element const& element)
{
    return is_control(element) && !lays_out_contents(element);
}

// An inline-level box that is one atomic box on its line. A <button> is one
// whatever its display says: an inline button is laid out as an
// inline-block (HTML §15.5.2), keeping the computed value it was given.
bool atomic_inline_box(dom::Element const& element, ComputedStyle const& style)
{
    return is_atomic_inline(style) || (lays_out_contents(element) && style.display == Display::Inline);
}

// CSS 2.1 §8.3.1: two adjoining vertical margins collapse into one — the
// larger of two positive margins, the more negative of two negative ones,
// the sum of a positive and a negative.
float collapse_margins(float a, float b)
{
    if (a >= 0 && b >= 0)
        return std::max(a, b);
    if (a < 0 && b < 0)
        return std::min(a, b);
    return a + b;
}

// Text that lays out as nothing between blocks.
bool is_blank(std::string const& text)
{
    for (char const c : text) {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f')
            return false;
    }
    return true;
}

// The document's element: its margins collapse with nothing.
bool is_root(dom::Element const& element)
{
    return element.parent() != nullptr && element.parent()->type() == dom::NodeType::Document;
}

// The clear a <br> carries: its CSS, else its clear attribute (all = both).
css::Clear break_clear(dom::Element const& element, ComputedStyle const& style)
{
    if (style.clear != css::Clear::None)
        return style.clear;
    dom::Attr const* attribute = element.find_attribute("clear");
    if (!attribute)
        return css::Clear::None;
    std::string_view const value = attribute->value;
    if (ascii_ci_equals(value, "left"))
        return css::Clear::Left;
    if (ascii_ci_equals(value, "right"))
        return css::Clear::Right;
    if (ascii_ci_equals(value, "all") || ascii_ci_equals(value, "both"))
        return css::Clear::Both;
    return css::Clear::None;
}

// An inline-level box that what is inside it is aligned through
// (css-inline-3 §4): its style, the box around it that is one too, and
// whether it is an atomic box (a picture, a control, an inline-block)
// rather than an inline box. A box is given one when it is moved off the
// baseline of the box around it, or holds one that is; the boxes between
// two of them sit on their parents' baselines and are left out.
struct AlignNode {
    ComputedStyle const* style = nullptr;
    std::shared_ptr<AlignNode> parent;
    bool atomic = false;
};

// One inline item: a word, a space, a hard break, or an image, carrying its style.
struct InlineItem {
    enum class Kind {
        Word,
        Space,
        HardBreak,
        Image,
        Float, // an out-of-flow box met here; style and element are its own
        Control, // a form control: an atomic box sized by its kind
        SoftBreak, // ends the line when it holds anything: a block inside inline content
        Absolute, // an absolutely positioned box met here: records its static position, takes no room
        Block, // an inline-block (or inline-flex, inline-grid, inline-table): an atomic box laid out as a block inside
        Table, // an anonymous inline-table around a run of table parts met in inline content (`nodes`)
        // Where an inline box opens and closes. Its margin, border and
        // padding on that side take room on the line (CSS 2.1 §9.4.2 and
        // §8.4); everything between the two is inside it.
        BoxStart,
        BoxEnd,
    };
    InlineItem(Kind the_kind, std::u32string the_text, ComputedStyle const* the_style,
        dom::Element const* the_element)
        : kind(the_kind)
        , text(std::move(the_text))
        , style(the_style)
        , element(the_element)
    {
    }
    Kind kind = Kind::Word;
    std::u32string text;
    ComputedStyle const* style = nullptr;
    dom::Element const* element = nullptr; // nearest element, for hit-testing
    std::shared_ptr<Bitmap const> image; // Kind::Image: the picture, or null while it is missing
    float image_density = 1; // Kind::Image: picture pixels per CSS px
    css::Clear clear = css::Clear::None; // Kind::HardBreak: the floats the next line starts below
    // The nearest inline box around this item (itself included) that it is
    // aligned through (see AlignNode). Null for content that sits on the
    // block's own baseline.
    std::shared_ptr<AlignNode> aligned;
    // The block's ::first-letter text when that asks for an initial letter
    // (css-inline-3 §7): set as a dropped, sunken or raised capital beside
    // the lines rather than on the first of them.
    bool initial_letter = false;
    std::vector<dom::Node const*> nodes; // Kind::Table: the table parts the anonymous table wraps
    // Whether a line may end in front of this item (UAX #14 over the text
    // of its paragraph, see wrap_opportunities). A word is cut at the
    // opportunities inside it before it is laid out, so every piece after
    // the first carries true.
    bool break_before = true;
    // Kind::BoxStart: the box opened before a block broke it (CSS 2.1
    // §9.2.1.1) and carries on here, with no edge on this side.
    bool resumed = false;
    // A word's or a space's text node, and the code point of its data the
    // item's first character came from (TextRun::source).
    dom::Node const* source = nullptr;
    std::uint32_t source_from = 0;
};

// What an item spells to the line breaker: its text; U+FFFC for an atomic
// inline, which a line may end on either side of (css-text-3 §5.4);
// nothing for a box out of the flow or the edge of an inline box, neither
// of which makes an opportunity of its own (§5.1).
bool is_atomic_inline(InlineItem const& item)
{
    return item.kind == InlineItem::Kind::Image || item.kind == InlineItem::Kind::Control
        || item.kind == InlineItem::Kind::Block || item.kind == InlineItem::Kind::Table;
}

// The invisible characters with a say in where a line ends and in nothing
// else: a zero width space is a break opportunity, a word joiner (U+2060,
// and U+FEFF) forbids one, a zero width joiner forbids one after itself,
// and a soft hyphen offers one after itself — a line that ends there ends
// with a hyphen.
bool is_break_control(char32_t c)
{
    return c == 0x200B || c == 0x200D || c == 0x2060 || c == 0xFEFF || c == 0x00AD;
}

// The formatting characters of UAX #9: the marks (LRM, RLM, ALM), the
// embeddings and overrides with their pop, the isolates with theirs.
// Spelled in the text they have the say the ones `unicode-bidi` writes
// have.
bool is_bidi_control(char32_t c)
{
    return c == 0x200E || c == 0x200F || c == 0x061C || (c >= 0x202A && c <= 0x202E)
        || (c >= 0x2066 && c <= 0x2069);
}

// What a word's text draws and measures. Both kinds of control stay in the
// text for the line breaker's sake and the bidi algorithm's, and come out
// here; a preserved tab stays a tab for the bidi algorithm, which reads it
// as a segment separator, and is 8 spaces here — short of a real tab stop.
// `keep_joiner` keeps the zero width joiner, for text that is shaped: it
// asks for the joined forms of the letters around it and joins emoji into
// one picture, and the shaper draws nothing for it (the built-in face
// alone would give it a whole advance).
std::u32string drawn_text(std::u32string_view text, bool keep_joiner = false)
{
    std::u32string out;
    out.reserve(text.size());
    for (char32_t const c : text) {
        if (c == U'\t')
            out.append(8, U' ');
        else if (keep_joiner && c == 0x200D)
            out.push_back(c);
        else if (!is_break_control(c) && !is_bidi_control(c))
            out.push_back(c);
    }
    return out;
}

// The text around a word in its paragraph, for a word whose letters may
// join (a script that joins starts at U+0600): what the words and spaces
// next to it end and start with, across the edges of inline boxes, up to an
// atomic box, a break or a float — the context its letters take their
// forms from (text/ShapedText.h).
void word_context_of(std::vector<InlineItem> const& items, std::size_t index, std::u32string_view word,
    std::u32string& before, std::u32string& after)
{
    constexpr std::size_t reach = 8;
    if (std::none_of(word.begin(), word.end(), [](char32_t c) { return c >= 0x0600; }))
        return;
    auto const text_of = [](InlineItem const& item) -> bool {
        return item.kind == InlineItem::Kind::Word || item.kind == InlineItem::Kind::Space;
    };
    auto const passes = [](InlineItem const& item) {
        return item.kind == InlineItem::Kind::BoxStart || item.kind == InlineItem::Kind::BoxEnd;
    };
    for (std::size_t k = index; k-- > 0 && before.size() < reach;) {
        if (passes(items[k]))
            continue;
        if (!text_of(items[k]))
            break;
        before.insert(0, drawn_text(items[k].text, true));
    }
    for (std::size_t k = index + 1; k < items.size() && after.size() < reach; ++k) {
        if (passes(items[k]))
            continue;
        if (!text_of(items[k]))
            break;
        after += drawn_text(items[k].text, true);
    }
}

// Whether text in this style hyphenates at all: not under `hyphens: none`,
// and not under `word-break: auto-phrase`, which suppresses hyphenation
// (css-text-4 §5.2).
bool hyphenates(ComputedStyle const& style)
{
    return style.hyphens != css::Hyphens::None && style.word_break != css::WordBreak::AutoPhrase;
}

// Whether a word ends with a soft hyphen that hyphenates: a line that ends
// right after it ends with a hyphen (css-text-3 §6.1).
bool hyphenates_after(InlineItem const& item)
{
    return item.kind == InlineItem::Kind::Word && !item.text.empty() && item.text.back() == 0x00AD
        && hyphenates(*item.style);
}

// Whether a character is a space a word may end with: a preserved space
// where white-space keeps spaces, or any other space separator (Zs but
// for the space and the no-break space). Such a tail is never a place to
// end a line in front of, so it is never sliced off: under pre-wrap and
// under the collapsing values it hangs past the line's end, counted for
// neither the fit nor the alignment (css-text-3 §4.1.3); under
// break-spaces it takes its room and overflows when it must.
bool is_trailing_space(char32_t c, WhiteSpace mode)
{
    if (c == U' ')
        return mode == WhiteSpace::PreWrap || mode == WhiteSpace::BreakSpaces;
    return is_other_space_separator(c);
}

// Where a word's trailing spaces begin: the index past its last other character.
std::size_t trailing_spaces_from(std::u32string_view word, WhiteSpace mode)
{
    std::size_t kept = word.size();
    while (kept > 0 && is_trailing_space(word[kept - 1], mode))
        --kept;
    return kept;
}

// How CSS tailors the line breaker for a character, from its style: the
// white-space, word-break and line-break properties (css-text-3 §3,
// §5.2, §5.3).
std::uint8_t line_break_tailoring(ComputedStyle const& style)
{
    // No dictionary yet for the scripts that need one, so their lines end
    // between clusters (css-text-3 §5.1: some fallback must be made) —
    // unless word-break: manual asks for no word finding at all.
    std::uint8_t flags = style.word_break == css::WordBreak::Manual ? 0 : line_break_tailor_clusters;
    if (style.white_space == WhiteSpace::BreakSpaces)
        flags |= line_break_tailor_break_spaces;
    if (style.word_break == css::WordBreak::BreakAll)
        flags |= line_break_tailor_break_all;
    if (style.word_break == css::WordBreak::KeepAll)
        flags |= line_break_tailor_keep_all;
    if (style.line_break == css::LineBreakMode::Loose || style.line_break == css::LineBreakMode::Normal)
        flags |= line_break_tailor_normal;
    if (style.line_break == css::LineBreakMode::Loose)
        flags |= line_break_tailor_loose;
    if (style.line_break == css::LineBreakMode::Anywhere)
        flags |= line_break_tailor_anywhere;
    return flags;
}

// The soft wrap opportunities of a run of items: UAX #14 over the text of
// each paragraph — the run up to a forced break — tells every item whether
// a line may end in front of it, and a word with an opportunity inside it
// is cut into the pieces between them, so a line can end at any of them:
// after a hyphen or a slash, between ideographs. A word that keeps its
// spaces (white-space: nowrap, pre) is left whole. `levels` (when it holds
// anything) is cut alongside, a piece taking its word's level. A mandatory
// break inside a word (U+2028, a form feed) is taken as a soft one: CSS
// forces a line end at a segment break or a <br>, and those arrive as
// items of their own.
std::vector<InlineItem> wrap_opportunities(std::vector<InlineItem> const& items, std::vector<std::uint8_t>& levels)
{
    constexpr char32_t object = 0xFFFC;
    std::vector<InlineItem> out;
    std::vector<std::uint8_t> out_levels;
    out.reserve(items.size());
    auto const paragraph = [&](std::size_t first, std::size_t last) {
        std::u32string text;
        std::vector<std::uint8_t> tailoring;
        std::vector<std::size_t> position(last - first);
        for (std::size_t i = first; i < last; ++i) {
            position[i - first] = text.size();
            if (items[i].kind == InlineItem::Kind::Word || items[i].kind == InlineItem::Kind::Space) {
                // A preserved tab wraps as the spaces it is drawn as: a line
                // may end after a run of spaces and tabs, never inside one.
                // A soft hyphen in text that does not hyphenate offers no
                // break, so it reads as a combining mark, which clings to
                // what is before it.
                bool const soft_hyphens_break = hyphenates(*items[i].style);
                for (char32_t const c : items[i].text)
                    text.push_back(c == U'\t' ? U' ' : (c == 0x00AD && !soft_hyphens_break ? char32_t { 0x0300 } : c));
                tailoring.insert(tailoring.end(), items[i].text.size(), line_break_tailoring(*items[i].style));
            } else if (is_atomic_inline(items[i])) {
                text.push_back(object);
                tailoring.push_back(line_break_tailoring(*items[i].style));
            }
        }
        std::vector<LineBreak> breaks = line_break_opportunities(text, tailoring);
        // A line may end either side of an atomic inline even where the
        // character beside it would allow no break (css-text-3 §5.1): the
        // punctuation no break may come before (LB13), a no-break space
        // (LB12). The glue of the other GL characters, of a word joiner and
        // of a zero width joiner holds, and a space or a zero width space
        // keeps its own rule: the break comes after it.
        auto const holds = [](char32_t c) {
            LineBreakClass const klass = line_break_class(c);
            return (klass == LineBreakClass::GL && c != 0xA0) || klass == LineBreakClass::WJ
                || klass == LineBreakClass::ZWJ || klass == LineBreakClass::SP || klass == LineBreakClass::ZW;
        };
        for (std::size_t i = first; i < last; ++i) {
            if (!is_atomic_inline(items[i]))
                continue;
            std::size_t const p = position[i - first];
            if (p > 0 && breaks[p] == LineBreak::None && !holds(text[p - 1]))
                breaks[p] = LineBreak::Allowed;
            if (p + 1 < text.size() && breaks[p + 1] == LineBreak::None && !holds(text[p + 1]))
                breaks[p + 1] = LineBreak::Allowed;
        }
        // A line may not end between two pieces of text that both keep
        // their lines whole (white-space: nowrap or pre): css-text-3 §5.1
        // gives the say to the nearest common ancestor of the two sides,
        // which is the one whose white-space both inherit when neither sets
        // its own. The block's own value has settled the rest already.
        auto const keeps_whole = [](ComputedStyle const* style) {
            return style && (style->white_space == WhiteSpace::NoWrap || style->white_space == WhiteSpace::Pre);
        };
        ComputedStyle const* previous = nullptr; // the style of the text or atomic inline before
        for (std::size_t i = first; i < last; ++i) {
            InlineItem const& item = items[i];
            std::size_t const p = position[i - first];
            bool const content = item.kind == InlineItem::Kind::Word || item.kind == InlineItem::Kind::Space
                || is_atomic_inline(item);
            // An inline box's opening edge is judged as what it opens onto,
            // whose white-space it passes down.
            bool const judged = content || item.kind == InlineItem::Kind::BoxStart;
            // The end of the text is a break for the text's sake (LB3), not
            // for an edge or an out-of-flow box standing there. An inline
            // box's opening edge stays with what follows it: the item right
            // after one shares its position, and the edge is the one that
            // answers for the two.
            bool const before = p < text.size() && breaks[p] != LineBreak::None
                && !(i > first && items[i - 1].kind == InlineItem::Kind::BoxStart)
                && !(judged && keeps_whole(previous) && keeps_whole(item.style));
            if (content)
                previous = item.style;
            std::uint8_t const level = levels.empty() ? 0 : levels[i];
            bool const whole = item.kind != InlineItem::Kind::Word || item.text.empty()
                || item.style->white_space == WhiteSpace::NoWrap
                || item.style->white_space == WhiteSpace::Pre;
            if (whole) {
                out.push_back(item);
                out.back().break_before = before;
                if (!levels.empty())
                    out_levels.push_back(level);
                continue;
            }
            std::size_t from = 0;
            for (std::size_t to = 1; to <= item.text.size(); ++to) {
                if (to < item.text.size() && breaks[p + to] == LineBreak::None)
                    continue;
                InlineItem piece = item;
                piece.text = item.text.substr(from, to - from);
                piece.source_from = item.source_from + static_cast<std::uint32_t>(from);
                piece.break_before = from == 0 ? before : true;
                out.push_back(std::move(piece));
                if (!levels.empty())
                    out_levels.push_back(level);
                from = to;
            }
        }
    };
    std::size_t first = 0;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (items[i].kind != InlineItem::Kind::HardBreak && items[i].kind != InlineItem::Kind::SoftBreak)
            continue;
        paragraph(first, i);
        out.push_back(items[i]);
        if (!levels.empty())
            out_levels.push_back(levels[i]);
        first = i + 1;
    }
    paragraph(first, items.size());
    if (!levels.empty())
        levels = std::move(out_levels);
    return out;
}

// Gives the items appended since `first` the inline box they were collected
// in as the box they are aligned through, when the box moves them off the
// line it is on itself — `moves`: a vertical-align, a dominant baseline of
// its own, a font whose alphabetic baseline is not its zero line — or when
// a box inside it does, which is then aligned through this one in turn.
void mark_aligned(std::vector<InlineItem>& items, std::size_t first, ComputedStyle const& box, bool moves)
{
    if (first >= items.size())
        return;
    if (!moves) {
        bool inner = false;
        for (std::size_t i = first; i < items.size() && !inner; ++i)
            inner = items[i].aligned != nullptr;
        if (!inner)
            return;
    }
    auto const node = std::make_shared<AlignNode>();
    node->style = &box;
    node->atomic = items[first].kind != InlineItem::Kind::BoxStart;
    for (std::size_t i = first; i < items.size(); ++i) {
        if (!items[i].aligned) {
            items[i].aligned = node;
            continue;
        }
        AlignNode* outermost = items[i].aligned.get();
        while (outermost->parent && outermost->parent != node)
            outermost = outermost->parent.get();
        if (outermost != node.get() && !outermost->parent)
            outermost->parent = node;
    }
}

// Whether an item puts something on a line: a word, a picture, a control
// or an inline-block (spaces and breaks alone make no line, and a float
// rides with content).
bool is_inline_content(InlineItem const& item)
{
    return item.kind == InlineItem::Kind::Word || item.kind == InlineItem::Kind::Image
        || item.kind == InlineItem::Kind::Control || item.kind == InlineItem::Kind::Block
        || item.kind == InlineItem::Kind::Table;
}

// Whether a run of inline items holding this one makes a line: content,
// or a forced break, which ends a line even with nothing on it — a <br>
// alone between two blocks is a line of its own height in every engine.
// (So does an inline box with a margin, a border or padding at an end
// along the line, however empty: css-inline-3 §2.1 leaves only a line
// with none of those a phantom.)
// Each end of the box answers for itself: where a block breaks the box in
// two, the piece before it has the opening edge alone and the piece after
// it the closing one. The side a box opens on is its own direction's start.
bool has_inline_edge(ComputedStyle const& style, bool left)
{
    auto const some = [](LengthPercent const& length) {
        return !length.is_auto() && !(length.kind == LengthPercent::Kind::Px && length.value == 0);
    };
    auto const drawn = [](css::BorderSide const& border) {
        return border.width > 0 && border.style != css::BorderStyle::None && border.style != css::BorderStyle::Hidden;
    };
    return left ? some(style.margin_left) || some(style.padding_left) || drawn(style.border_left)
                : some(style.margin_right) || some(style.padding_right) || drawn(style.border_right);
}

bool has_inline_edges(ComputedStyle const& style)
{
    return has_inline_edge(style, true) || has_inline_edge(style, false);
}

bool makes_line(InlineItem const& item)
{
    if (is_inline_content(item) || item.kind == InlineItem::Kind::HardBreak)
        return true;
    if ((item.kind != InlineItem::Kind::BoxStart && item.kind != InlineItem::Kind::BoxEnd) || !item.style)
        return false;
    bool const opens = item.kind == InlineItem::Kind::BoxStart;
    return has_inline_edge(*item.style, opens == (item.style->direction != css::Direction::Rtl));
}

// A replaced element's used size, in px.
struct ReplacedSize {
    float width = 0;
    float height = 0;
};

// width="123" / width="50%": the presentational sizes an <img> carries.
std::optional<LengthPercent> attribute_length(dom::Element const& element, char const* name)
{
    dom::Attr const* attribute = element.find_attribute(name);
    if (!attribute)
        return std::nullopt;
    std::string_view text = attribute->value;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n'))
        text.remove_prefix(1);
    float value = 0;
    std::size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') {
        value = value * 10 + static_cast<float>(text[digits] - '0');
        ++digits;
    }
    if (digits == 0)
        return std::nullopt;
    if (digits < text.size() && text[digits] == '%')
        return LengthPercent::percent_of(value);
    return LengthPercent::px(value);
}

// A non-negative integer attribute (size, cols, rows), else the fallback.
int attribute_int(dom::Element const& element, char const* name, int fallback)
{
    dom::Attr const* attribute = element.find_attribute(name);
    if (!attribute)
        return fallback;
    std::string_view text = attribute->value;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n'))
        text.remove_prefix(1);
    int value = 0;
    std::size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9' && value < 100000) {
        value = value * 10 + (text[digits] - '0');
        ++digits;
    }
    return digits == 0 ? fallback : value;
}

// Whether a written size names the border box rather than the content box.
bool sizes_border_box(ComputedStyle const& style)
{
    return style.box_sizing == css::BoxSizing::BorderBox;
}

// A written size as a content size. Under border-box the padding and the
// borders are counted inside the written value, so they come off it, and
// what is left is floored at zero.
float as_content_size(ComputedStyle const& style, float written, float edges)
{
    return sizes_border_box(style) ? std::max(0.0f, written - edges) : written;
}

// A size written as one of css-sizing-3 §5's content keywords, given the
// box's own min-content and max-content sizes and the room it has to grow
// into: its narrowest, its widest, or — for fit-content — the narrowest
// held up to the room but never past the widest, which is the same formula
// shrink-to-fit has always used. Callers ask `is_content_size()` first.
float content_size_of(LengthPercent const& size, float min_content, float max_content, float available)
{
    if (size.kind == LengthPercent::Kind::MinContent)
        return min_content;
    if (size.kind == LengthPercent::Kind::MaxContent)
        return max_content;
    return std::min(std::max(min_content, available), max_content);
}

// What a box carries either side of its content, and above and below it.
// A percentage padding is of the containing width in both axes, as CSS
// says; without a containing width to go on it reads as zero.
float horizontal_edges_of(ComputedStyle const& style, float containing_width)
{
    return resolve(style.padding_left, containing_width) + resolve(style.padding_right, containing_width)
        + style.border_left.width + style.border_right.width;
}

float vertical_edges_of(ComputedStyle const& style, float containing_width)
{
    return resolve(style.padding_top, containing_width) + resolve(style.padding_bottom, containing_width)
        + style.border_top.width + style.border_bottom.width;
}

// A width held within the style's min-width and max-width, percentages
// against the containing width; an auto minimum is zero, an auto maximum
// is none. `horizontal_edges` is what the box carries either side, needed
// only to read a border-box bound as a content one — left out, it is taken
// from the style, which is right whenever the padding is not a percentage
// of a width this call was not told.
float clamp_width(ComputedStyle const& style, float width, float containing_width,
    std::optional<float> horizontal_edges = std::nullopt)
{
    // A percentage bound needs a containing width to resolve against;
    // without one (intrinsic sizing) it reads as none.
    auto const applies = [&](LengthPercent const& bound) {
        return !bound.is_auto() && (bound.kind == LengthPercent::Kind::Px || containing_width > 0);
    };
    float const edges = horizontal_edges.value_or(horizontal_edges_of(style, containing_width));
    auto const bound = [&](LengthPercent const& length) {
        return as_content_size(style, resolve(length, containing_width), edges);
    };
    if (applies(style.max_width))
        width = std::min(width, bound(style.max_width));
    if (applies(style.min_width))
        width = std::max(width, bound(style.min_width));
    return std::max(0.0f, width);
}

// The size contain-intrinsic-size gives a box on an axis: under `auto`, the
// element's last remembered size there when it has one (css-sizing-4
// §6.3; remembered in its writing mode's axes), else the length written;
// nullopt when it gives none.
// Which axis is the box's inline one: across in its own writing mode,
// read in the frame it is laid out in — a vertical subtree is laid out
// turned, its inline axis as the frame's width.
bool inline_is_width(ComputedStyle const& style, bool vertical_frame)
{
    return css::is_vertical(style.writing_mode) == vertical_frame;
}

std::optional<float> intrinsic_given(ComputedStyle const& style, dom::Element const* element, bool width_axis,
    bool vertical_frame = false)
{
    ComputedStyle::ContainIntrinsic const& intrinsic = width_axis ? style.contain_intrinsic_width : style.contain_intrinsic_height;
    if (intrinsic.automatic && element && element->last_remembered_size) {
        bool const inline_axis = width_axis == inline_is_width(style, vertical_frame);
        return inline_axis ? element->last_remembered_size->inline_size : element->last_remembered_size->block_size;
    }
    return intrinsic.length;
}

// Size containment (css-contain-2 §3.2) on an axis: the content size a
// box under it takes there in place of its content's — its
// contain-intrinsic size, else nothing at all — or nullopt for a box not
// contained that way. Size containment holds on both axes, inline-size
// containment on the inline one; neither touches a table-internal box,
// and a non-atomic inline box never asks.
std::optional<float> contained_size(ComputedStyle const& style, dom::Element const* element, bool width_axis,
    bool vertical_frame)
{
    if (css::is_table_internal(style.display) && style.display != css::Display::TableCaption)
        return std::nullopt;
    std::uint8_t const contain = style.used_contain();
    bool const inline_axis = width_axis == inline_is_width(style, vertical_frame);
    bool const contained = (contain & ComputedStyle::contain_size) != 0
        || (inline_axis && (contain & ComputedStyle::contain_inline_size) != 0);
    if (!contained)
        return std::nullopt;
    return intrinsic_given(style, element, width_axis, vertical_frame).value_or(0.0f);
}

// The same for a height: a length always, a percentage only against a
// definite containing height — without one it reads as none, as the
// specification says.
float clamp_height(ComputedStyle const& style, float height, std::optional<float> containing_height = std::nullopt,
    std::optional<float> vertical_edges = std::nullopt)
{
    auto const applies = [&](LengthPercent const& bound) {
        return !bound.is_auto() && (bound.kind == LengthPercent::Kind::Px || containing_height.has_value());
    };
    // A vertical percentage padding is of the containing WIDTH, which this
    // call does not know; a caller with padding written that way passes the
    // edges in rather than leaving them to be read off the style here.
    float const edges = vertical_edges.value_or(vertical_edges_of(style, 0));
    auto const bound = [&](LengthPercent const& length) {
        return as_content_size(style, resolve(length, containing_height.value_or(0)), edges);
    };
    if (applies(style.max_height))
        height = std::min(height, bound(style.max_height));
    if (applies(style.min_height))
        height = std::max(height, bound(style.min_height));
    return std::max(0.0f, height);
}

// A written height: a length, or a percentage of a definite containing
// height; nullopt when it is auto or has no base.
std::optional<float> definite_height_of(ComputedStyle const& style, std::optional<float> containing_height,
    std::optional<float> vertical_edges = std::nullopt)
{
    float const edges = vertical_edges.value_or(vertical_edges_of(style, 0));
    if (style.height.is_auto())
        return std::nullopt;
    if (style.height.kind == LengthPercent::Kind::Px)
        return as_content_size(style, style.height.value, edges);
    if (containing_height)
        return as_content_size(style, resolve(style.height, *containing_height), edges);
    return std::nullopt;
}

// The used size of a replaced box from its CSS width and height, else its
// width and height attributes, else its intrinsic size. With `keep_ratio`
// one given dimension scales the other by the intrinsic ratio (a picture);
// without it the other stays intrinsic (a control). A box wider than its
// container shrinks to fit, and min/max bounds hold it, the ratio kept.
// nullopt when nothing sizes it.
// `edges_inside` says the size returned already covers the box's border and
// padding — true of a form control, whose own edges live inside the size it
// reports — so a border-box width names it directly and nothing comes off.
std::optional<ReplacedSize> sized_box(dom::Element const& element, ComputedStyle const& style,
    std::optional<ReplacedSize> const& intrinsic, float containing_width, bool keep_ratio,
    std::optional<float> containing_height = std::nullopt, bool edges_inside = false)
{
    // What the width and height attributes say is in the cascade already, as
    // presentational hints (css::presentational_hints): a width or a height
    // that comes out `auto` is the author's own word — `height: auto` on a
    // picture that is as wide as its column — and the attribute has no second
    // say here. What the attributes give a picture is a ratio to keep until
    // its own is known, and that arrives as `intrinsic` (replaced_size).
    // An <svg>'s own width and height are not among those hints: they are
    // read here, as they always were.
    LengthPercent width = style.width;
    LengthPercent height = style.height;
    if (element.is_svg("svg")) {
        if (width.is_auto()) {
            if (std::optional<LengthPercent> const attribute = attribute_length(element, "width"))
                width = *attribute;
        }
        if (height.is_auto()) {
            if (std::optional<LengthPercent> const attribute = attribute_length(element, "height"))
                height = *attribute;
        }
        // The <svg> that is its document's element fills the viewport where
        // it says nothing else (SVG 2 §8.2: an auto size there is 100%).
        if (element.parent() == &element.document()) {
            if (width.is_auto())
                width = LengthPercent::percent_of(100);
            if (height.is_auto())
                height = LengthPercent::percent_of(100);
        }
    }
    float const intrinsic_width = intrinsic ? intrinsic->width : 0;
    float const intrinsic_height = intrinsic ? intrinsic->height : 0;
    // The ratio the box keeps, width over height: the style's aspect-ratio —
    // unless it says `auto` as well and the content has a ratio of its own —
    // else the content's own, for the kinds that keep one. Under border-box
    // the style's ratio is the border box's (css-sizing-4 §5.1).
    bool const own_ratio = keep_ratio && intrinsic_width > 0 && intrinsic_height > 0;
    // An audio element's controls take no ratio from the style: Chrome and
    // Firefox both leave them at their own size.
    bool const styled_ratio = style.aspect_ratio.ratio > 0 && !(style.aspect_ratio.with_auto && own_ratio) && !element.is_html("audio");
    float const ratio = styled_ratio ? style.aspect_ratio.ratio : own_ratio ? intrinsic_width / intrinsic_height : 0.0f;
    bool const of_border_box = styled_ratio && !edges_inside && sizes_border_box(style);
    // What the box carries either side of its picture. Under border-box the
    // written width and height hold these, so they come off the used size.
    // Vertical padding percentages are of the containing width, as CSS says.
    float const horizontal_edges = edges_inside ? 0.0f : horizontal_edges_of(style, containing_width);
    float const vertical_edges = edges_inside ? 0.0f : vertical_edges_of(style, containing_width);
    std::optional<float> used_width;
    std::optional<float> used_height;
    if (!width.is_auto())
        used_width = as_content_size(style, resolve(width, containing_width), horizontal_edges);
    if (!height.is_auto()) {
        // A percentage height needs a definite containing height; without one it is auto.
        if (height.kind == LengthPercent::Kind::Px)
            used_height = as_content_size(style, height.value, vertical_edges);
        else if (containing_height)
            used_height = as_content_size(style, resolve(height, *containing_height), vertical_edges);
    }
    // One side from the other by the ratio: of the content boxes, or of the
    // border boxes when that is what the style's ratio is of.
    auto const height_for = [&](float content_width) {
        return of_border_box ? std::max(0.0f, (content_width + horizontal_edges) / ratio - vertical_edges)
                             : content_width / ratio;
    };
    auto const width_for = [&](float content_height) {
        return of_border_box ? std::max(0.0f, (content_height + vertical_edges) * ratio - horizontal_edges)
                             : content_height * ratio;
    };
    bool const scales = ratio > 0 && (keep_ratio || styled_ratio);
    if (!used_width && !used_height) {
        if (!intrinsic)
            return std::nullopt;
        used_width = intrinsic_width;
        used_height = styled_ratio ? height_for(intrinsic_width) : intrinsic_height;
    } else if (!used_width) {
        if (scales)
            used_width = width_for(*used_height);
        else
            used_width = !keep_ratio && intrinsic ? intrinsic_width : *used_height;
    } else if (!used_height) {
        if (scales)
            used_height = height_for(*used_width);
        else
            used_height = !keep_ratio && intrinsic ? intrinsic_height : *used_width;
    }
    // A box wider than its container stays as wide as it was made, and
    // overflows: a picture is kept inside its column by the author's
    // max-width, and one given `width: 300%` inside a box that clips — a
    // sprite sheet showing one of its tiles — is meant to be three boxes wide.
    // The bounds: a width held by its bounds scales the height with it
    // when the ratio is kept, then the height's own bounds hold that.
    if (float const bounded = clamp_width(style, *used_width, containing_width, horizontal_edges);
        bounded != *used_width) {
        if (scales && *used_width > 0)
            used_height = *used_height * bounded / *used_width;
        used_width = bounded;
    }
    if (float const bounded = clamp_height(style, *used_height, containing_height, vertical_edges);
        bounded != *used_height) {
        if (scales && *used_height > 0)
            used_width = *used_width * bounded / *used_height;
        used_height = bounded;
    }
    return ReplacedSize { std::max(0.0f, *used_width), std::max(0.0f, *used_height) };
}

// A replaced element: a picture, an inline <svg> — a box of its own,
// drawn from its content — or one of the embedded kinds that lay out as a
// box of their own and show none of their children (an iframe, a canvas,
// a video, an audio element's controls, an embed or an object).
bool is_replaced(dom::Element const& element)
{
    return element.is_html("img") || element.is_html("iframe") || element.is_html("canvas")
        || element.is_html("video") || element.is_html("audio") || element.is_html("embed") || element.is_html("object")
        || element.is_svg("svg");
}

// A replaced element with an intrinsic ratio: a picture, a canvas (whose
// size is its own), or an <svg> with a viewBox. An iframe, an embed, an
// object or a video without a picture has a default size but no ratio:
// one written dimension leaves the other at its default.
bool keeps_ratio(dom::Element const& element)
{
    if (element.is_svg("svg"))
        return svg::intrinsic_size(element).ratio.has_value();
    return element.is_html("img") || element.is_html("canvas");
}

// And a video once it has a picture: the video's own size and shape (HTML
// §4.8.12's natural dimensions of the video's playback area).
bool keeps_ratio(dom::Element const& element, Bitmap const* picture)
{
    // An SVG picture may say it has no ratio of its own (no viewBox, and
    // not both a width and a height): then each side is its own or the
    // default, as an embedded box's is (css-images-3 §5.1).
    if (picture && element.is_html("img") && !picture->natural.ratio)
        return false;
    return keeps_ratio(element) || (picture != nullptr && element.is_html("video"));
}

// The part of a picture object-view-box frames (css-images-5 §2), in the
// picture's own px from its corner; nullopt when it frames nothing (an
// empty rectangle is as no view box at all).
struct ViewRect {
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
};

std::optional<ViewRect> view_rect(css::ObjectViewBox const& box, float picture_width, float picture_height)
{
    auto const across = [&](std::size_t i) { return resolve(box.values[i], picture_width); };
    auto const down = [&](std::size_t i) { return resolve(box.values[i], picture_height); };
    float left = 0;
    float top = 0;
    float right = picture_width;
    float bottom = picture_height;
    switch (box.kind) {
    case css::ObjectViewBox::Kind::Inset:
        top = down(0);
        right = picture_width - across(1);
        bottom = picture_height - down(2);
        left = across(3);
        break;
    case css::ObjectViewBox::Kind::Rect:
        if (!box.automatic[0])
            top = down(0);
        if (!box.automatic[1])
            right = across(1);
        if (!box.automatic[2])
            bottom = down(2);
        if (!box.automatic[3])
            left = across(3);
        break;
    case css::ObjectViewBox::Kind::Xywh:
        left = across(0);
        top = down(1);
        right = left + across(2);
        bottom = top + down(3);
        break;
    }
    if (!(right > left) || !(bottom > top))
        return std::nullopt;
    return ViewRect { left, top, right - left, bottom - top };
}

// An image box: the picture's pixels over the density its source was
// chosen at give the intrinsic size. An embedded element with no picture
// of its own has none, and CSS 2.1 §10.3.2 gives it 300 by 150. An <svg>
// has what its attributes say: an absolute width and height, else the
// ratio of its viewBox — and with only a ratio, no size of its own, so it
// takes the width it has and follows the ratio down (§10.3.2's
// suggestion, which is what every engine does with a responsive picture).
std::optional<ReplacedSize> replaced_size(dom::Element const& element, ComputedStyle const& style,
    Bitmap const* image, float density, float containing_width,
    std::optional<float> containing_height = std::nullopt, float device_scale = 1, bool no_content = false, bool turned = false)
{
    // The sizes an element states for itself are CSS px; the layout's are
    // device px.
    float const scale = device_scale > 0 ? device_scale : 1.0f;
    std::optional<ReplacedSize> intrinsic;
    // A canvas's picture is its bitmap, which its attributes size: those,
    // in CSS px, are its size whatever picture it shows.
    if (image && !image->natural.width && !image->natural.height && !image->natural.ratio
        && (element.is_html("object") || element.is_html("embed"))) {
        // A drawing with no size or ratio of its own, shown as a document
        // would be: as wide as there is room (its width is 100%), and the
        // 150 px a height of `auto` comes to (CSS 2 §10.6.2).
        intrinsic = ReplacedSize { containing_width > 0 ? containing_width : 300 * scale, 150 * scale };
    } else if (image && !element.is_html("canvas")) {
        float const px_per_pixel = density > 0 ? 1.0f / density : 1.0f;
        intrinsic = ReplacedSize { static_cast<float>(image->width()) * px_per_pixel,
            static_cast<float>(image->height()) * px_per_pixel };
    } else if (element.is_svg("svg")) {
        svg::IntrinsicSize const own = svg::intrinsic_size(element);
        if (own.width && own.height)
            intrinsic = ReplacedSize { *own.width * scale, *own.height * scale };
        else if (own.ratio && *own.ratio > 0) {
            if (own.width)
                intrinsic = ReplacedSize { *own.width * scale, *own.width * scale / *own.ratio };
            else if (own.height)
                intrinsic = ReplacedSize { *own.height * scale * *own.ratio, *own.height * scale };
            else if (containing_width > 0)
                intrinsic = ReplacedSize { containing_width, containing_width / *own.ratio };
            // Measured for its content size, with no width to take: a
            // height the style writes gives the width through the ratio,
            // and with neither it has no size of its own to offer.
            else if (style.height.kind == LengthPercent::Kind::Px && style.height.value > 0)
                intrinsic = ReplacedSize { style.height.value * *own.ratio, style.height.value };
            else
                intrinsic = ReplacedSize { 0, 0 };
        } else {
            intrinsic = ReplacedSize { own.width.value_or(300) * scale, own.height.value_or(150) * scale };
        }
    } else if (element.is_html("audio")) {
        // An audio element shows only its controls (no rule writes a size
        // for them): 300 by 54, as Chrome draws them.
        intrinsic = ReplacedSize { 300 * scale, 54 * scale };
    } else if (element.is_html("canvas")) {
        // A canvas's bitmap is as large as its attributes say, 300 by 150
        // where they say nothing (HTML §4.12.5): that is its size, and the
        // ratio it keeps when a style gives it one side. The attributes are
        // read by the rules for parsing non-negative integers: leading
        // whitespace and a plus sign, then the digits, whatever follows.
        auto const pixels = [&](char const* name, float otherwise) {
            dom::Attr const* const attribute = element.find_attribute(name);
            if (!attribute)
                return otherwise;
            std::string_view text = attribute->value;
            while (!text.empty() && (text[0] == ' ' || text[0] == '\t' || text[0] == '\n' || text[0] == '\f' || text[0] == '\r'))
                text.remove_prefix(1);
            if (!text.empty() && text[0] == '+')
                text.remove_prefix(1);
            if (text.empty() || text[0] < '0' || text[0] > '9')
                return otherwise;
            double value = 0;
            for (char const c : text) {
                if (c < '0' || c > '9')
                    break;
                value = value * 10 + (c - '0');
            }
            return value > 2147483647.0 ? otherwise : static_cast<float>(value);
        };
        intrinsic = no_content ? ReplacedSize { 0, 0 } : ReplacedSize { pixels("width", 300) * scale, pixels("height", 150) * scale };
    } else if (element.is_html("img")) {
        // A picture that has not arrived: its width and height attributes
        // say what shape it will be (HTML §15.4.3 maps them to
        // `aspect-ratio: auto w / h`), so a box as wide as its column is as
        // tall as the picture will make it, and the page does not jump.
        std::optional<LengthPercent> const wide = attribute_length(element, "width");
        std::optional<LengthPercent> const tall = attribute_length(element, "height");
        if (wide && tall && wide->kind == LengthPercent::Kind::Px && tall->kind == LengthPercent::Kind::Px && wide->value > 0
            && tall->value > 0)
            intrinsic = ReplacedSize { wide->value * scale, tall->value * scale };
    } else if (is_replaced(element)) {
        intrinsic = no_content ? ReplacedSize { 0, 0 } : ReplacedSize { 300 * scale, 150 * scale };
    }
    // The part object-view-box frames is the picture's size from here on.
    if (style.object_view_box && intrinsic && !element.is_svg("svg") && intrinsic->width > 0 && intrinsic->height > 0
        && (!image || (image->natural.width && image->natural.height))) {
        if (std::optional<ViewRect> const view = view_rect(*style.object_view_box, intrinsic->width, intrinsic->height))
            intrinsic = ReplacedSize { view->width, view->height };
    }
    // A natural size is the picture's own, across and down the page; laid
    // out in a vertical frame, whose inline axis runs down it, the two are
    // taken the other way round (css-writing-modes-4 §7.1: a replaced
    // box's natural dimensions are physical).
    if (turned && intrinsic)
        std::swap(intrinsic->width, intrinsic->height);
    // Size containment (css-contain-2 §3.2): the box is sized as if its
    // content had no size or ratio of its own — its contain-intrinsic
    // size, where it has one. The picture inside is fitted as it is.
    std::optional<float> const held_width = contained_size(style, &element, true, turned);
    std::optional<float> const held_height = contained_size(style, &element, false, turned);
    if (intrinsic && (held_width || held_height)) {
        if (held_width)
            intrinsic->width = *held_width;
        if (held_height)
            intrinsic->height = *held_height;
        // The ratio its width and height attributes give (HTML §15.4.3:
        // `aspect-ratio: auto w / h`) is no longer behind one of its own.
        std::optional<LengthPercent> const wide = attribute_length(element, "width");
        std::optional<LengthPercent> const tall = attribute_length(element, "height");
        // (With neither side written the two sizes it is given stand.)
        if (style.aspect_ratio.ratio <= 0 && held_width && held_height && !(style.width.is_auto() && style.height.is_auto()) && wide && tall
            && wide->kind == LengthPercent::Kind::Px
            && tall->kind == LengthPercent::Kind::Px && wide->value > 0 && tall->value > 0
            && (element.is_html("img") || element.is_html("video") || element.is_html("canvas") || element.is_html("input"))) {
            ComputedStyle with_ratio = style;
            with_ratio.aspect_ratio = css::AspectRatio { false, wide->value / tall->value };
            return sized_box(element, with_ratio, intrinsic, containing_width, false, containing_height);
        }
        return sized_box(element, style, intrinsic, containing_width, false, containing_height);
    }
    return sized_box(element, style, intrinsic, containing_width, keeps_ratio(element, image), containing_height);
}

// The edges an inline-level replaced box carries on its line: margins
// outside its border box, border and padding around its content.
struct InlineEdges {
    float margin_left = 0;
    float margin_right = 0;
    float margin_top = 0;
    float margin_bottom = 0;
    float left = 0; // border and padding
    float right = 0;
    float top = 0;
    float bottom = 0;
};

InlineEdges inline_edges(ComputedStyle const& style, float containing_width)
{
    InlineEdges edges;
    edges.margin_left = resolve(style.margin_left, containing_width);
    edges.margin_right = resolve(style.margin_right, containing_width);
    edges.margin_top = resolve(style.margin_top, containing_width);
    edges.margin_bottom = resolve(style.margin_bottom, containing_width);
    edges.left = style.border_left.width + resolve(style.padding_left, containing_width);
    edges.right = style.border_right.width + resolve(style.padding_right, containing_width);
    edges.top = style.border_top.width + resolve(style.padding_top, containing_width);
    edges.bottom = style.border_bottom.width + resolve(style.padding_bottom, containing_width);
    return edges;
}

// A float's margin box in page coordinates.
struct FloatBox {
    float left = 0;
    float right = 0;
    float top = 0;
    float bottom = 0;
    bool is_left = true;
    // An initial letter's exclusion: lines wrap around it as around a
    // float, and a later initial letter starts below it.
    bool initial_letter = false;
    // shape-outside: what lines keep clear of instead, within the box.
    std::shared_ptr<FloatOutline const> outline = nullptr;
    // Where the box's edge stands for a line over [y0, y1); nullopt where
    // its shape leaves the line alone.
    std::optional<float> edge(float y0, float y1) const
    {
        if (!outline)
            return is_left ? right : left;
        std::optional<std::pair<float, float>> const reach = outline->reach(y0, y1);
        if (!reach || (is_left ? reach->second <= left : reach->first >= right))
            return std::nullopt;
        return is_left ? std::min(reach->second, right) : std::max(reach->first, left);
    }
};

// The floats of one block formatting context, in placement order: line
// boxes and boxes with their own context are measured against them.
struct FloatContext {
    std::vector<FloatBox> floats;

    struct Band {
        float left;
        float right;
    };

    // The room at `y` between the floats there, within [left, right]: what
    // another float has, their margin boxes in its way.
    Band band_at(float y, float left, float right) const
    {
        Band band { left, right };
        for (FloatBox const& box : floats) {
            if (box.top > y || box.bottom <= y)
                continue;
            if (box.is_left)
                band.left = std::max(band.left, box.right);
            else
                band.right = std::min(band.right, box.left);
        }
        return band;
    }

    // The same for a line, which a float's shape makes way for.
    Band line_band_at(float y, float left, float right) const { return line_band_over(y, y, left, right); }
    Band line_band_over(float y0, float y1, float left, float right) const
    {
        Band band { left, right };
        for (FloatBox const& box : floats) {
            if (y0 == y1 ? (box.top > y0 || box.bottom <= y0) : (box.top >= y1 || box.bottom <= y0))
                continue;
            std::optional<float> const edge = box.edge(y0, y1);
            if (!edge)
                continue;
            if (box.is_left)
                band.left = std::max(band.left, *edge);
            else
                band.right = std::min(band.right, *edge);
        }
        return band;
    }
    // Where a line that has no room at `y` tries next: beside a shape the
    // room changes all the way down, so a little lower.
    std::optional<float> next_line_place(float y) const
    {
        for (FloatBox const& box : floats) {
            if (box.outline && box.top <= y && box.bottom > y)
                return std::min(box.bottom, std::floor(y) + 1);
        }
        std::optional<float> next = next_bottom(y);
        return next;
    }

    // The room between the floats anywhere within [y0, y1): what a line
    // box or a box with its own formatting context, that tall, may use
    // without overlapping a float along its height (CSS 2.1 §9.5).
    Band band_over(float y0, float y1, float left, float right) const
    {
        Band band { left, right };
        for (FloatBox const& box : floats) {
            if (box.top >= y1 || box.bottom <= y0)
                continue;
            if (box.is_left)
                band.left = std::max(band.left, box.right);
            else
                band.right = std::min(band.right, box.left);
        }
        return band;
    }

    // The nearest float bottom below `y`: where the band may next widen.
    std::optional<float> next_bottom(float y) const
    {
        std::optional<float> next;
        for (FloatBox const& box : floats) {
            if (box.bottom > y && (!next || box.bottom < *next))
                next = box.bottom;
        }
        return next;
    }

    // `y`, or the bottom of the lowest float a clear names, whichever is lower.
    float cleared_y(css::Clear clear, float y) const
    {
        for (FloatBox const& box : floats) {
            bool const named = clear == css::Clear::Both
                || (clear == css::Clear::Left && box.is_left)
                || (clear == css::Clear::Right && !box.is_left);
            if (named)
                y = std::max(y, box.bottom);
        }
        return y;
    }

    bool shaped() const
    {
        return std::any_of(floats.begin(), floats.end(), [](FloatBox const& box) { return box.outline != nullptr; });
    }

    std::optional<float> lowest_bottom() const
    {
        std::optional<float> lowest;
        for (FloatBox const& box : floats) {
            if (!lowest || box.bottom > *lowest)
                lowest = box.bottom;
        }
        return lowest;
    }
};

// How a block is laid out beyond what its style says: a float or a flex
// item arrives with its size settled by its formatting context.
struct BlockOptions {
    std::optional<float> content_width; // the used content width, whatever the style says
    std::optional<float> content_height; // the used content height, likewise
    // A table cell: CSS 2.1 §17.5.3 makes its written height a floor for the
    // row, not a size for the box — the row settles first and the cell's
    // content is then aligned inside it. The box is laid out to its content
    // and the caller carries the floor, so `vertical-align` has room to work.
    bool height_is_minimum = false;
    // A list item whose marker goes INSIDE its box: the marker's text, to be
    // put at the head of the item's own inline content so the first line
    // begins with it and everything else moves along. Empty for a marker
    // that hangs outside, which is placed after the box is laid out.
    std::u32string inside_marker;
    bool zero_auto_margins = false; // floats and flex items: auto margins are zero, never centering
    // The containing block reads right to left, so an over-constrained box
    // settles against its right edge (§10.3.3). It is the CONTAINING
    // block's direction that decides this, not the box's own, and only a
    // box in normal flow is placed by that rule.
    bool containing_rtl = false;
    bool own_context = false; // the box forms its own formatting context regardless of style
    // The containing block's content height when it is definite: the base
    // for percentage heights (and min/max-height) of this box.
    std::optional<float> containing_height;
    // The content width or height above was set by stretch alignment (a
    // grid item's justify-self or align-self): a picture takes it whatever
    // its own size, and a side not stretched follows the picture's ratio.
    bool stretched_width = false;
    bool stretched_height = false;
    // The containing block's justify-items, which a block-level box whose
    // justify-self is auto is placed by (css-align-3 §6.1.1).
    css::AlignmentWord containing_justify_items = {};
    // The containing block's text-align: -webkit-left (1), -webkit-center
    // (2) or -webkit-right (3), which place a block-level box whose own
    // alignment and margins say nothing (HTML §15.3.4); 0 for none.
    std::uint8_t containing_block_align = 0;
    // text-box-trim reaching in from a box around this one (css-inline-3
    // §6.2): 1 when this box's first formatted line is that box's too, 2
    // when its last is. The box's own border or padding on that side stops
    // it, as does anything that is not a block container.
    std::uint8_t trim = 0;
    bool operator==(BlockOptions const&) const = default;
};

// SASHFOLD_TRACE_LAYOUT: where a layout of the page went — how often the
// boxes were laid out against how many elements there are, and the time in
// measuring text, intrinsic sizes and lines — printed for a layout of 5 ms
// and more. Per thread, as each page lays out on its own.
struct LayoutCensus {
    std::uint64_t blocks = 0;
    std::uint64_t lines = 0;
    std::uint64_t intrinsics = 0;
    std::uint64_t measures = 0;
    std::uint64_t boxes_kept = 0;
    std::uint64_t why[6] = {}; // clamps, spanner, details, frame, out of flow, misses
    std::unordered_map<dom::Element const*, std::pair<int, int>> per_element; // calls, of them own context
    double lines_ms = 0;
    double intrinsics_ms = 0;
    double measures_ms = 0;
};
thread_local LayoutCensus t_census;
bool layout_traced()
{
    static bool const asked = [] { char const* const value = std::getenv("SASHFOLD_TRACE_LAYOUT"); return value && *value && *value != '0'; }();
    return asked;
}
struct CensusTimer {
    double* into;
    std::chrono::steady_clock::time_point started;
    explicit CensusTimer(double* where)
        : into(layout_traced() ? where : nullptr)
        , started(into ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {})
    {
    }
    ~CensusTimer()
    {
        if (into)
            *into += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    }
    CensusTimer(CensusTimer const&) = delete;
    CensusTimer& operator=(CensusTimer const&) = delete;
};

struct Intrinsic {
    float min = 0; // the widest thing that cannot break: a word, a picture
    float max = 0; // everything on one line
};

// An element's intrinsic widths as measured (Layouter::intrinsic_widths).
struct IntrinsicKey {
    dom::Element const* element;
    ComputedStyle const* style;
    css::WritingMode mode;
    std::optional<float> height;
    bool operator==(IntrinsicKey const&) const = default;
};
struct IntrinsicKeyHash {
    std::size_t operator()(IntrinsicKey const& key) const
    {
        std::size_t hash = std::hash<void const*> {}(key.element);
        hash = hash * 31 + std::hash<void const*> {}(key.style);
        hash = hash * 31 + static_cast<std::size_t>(key.mode);
        hash = hash * 31 + (key.height ? std::hash<float> {}(*key.height) : 7u);
        return hash;
    }
};

// Kept across layouts: with the style clock of the layout that measured it.
struct KeptIntrinsic {
    Intrinsic widths;
    std::uint32_t stamp = 0;
};

struct HeightsRead {
    bool percent = false; // a percentage of a height, or a picture or control: read from more than the keys
    bool shared = false; // a container that shares out a definite height
    // Of those, what reads from outside the box and its keys altogether: a
    // control's state, a subgrid's tracks, an <svg>'s percentage size, a
    // remembered size, skipped content. A percentage of a height alone
    // resolves against the containing height in the key and the box's own.
    bool beyond = false;
};

// The boxes of their own formatting context laid out so far in this
// layout (layout_block): by element, style object, containing width,
// list depth and every option, the fragment and where it was laid.
struct BoxKey {
    dom::Element const* element;
    ComputedStyle const* style;
    float containing_width;
    int list_depth;
    BlockOptions options;
    bool operator==(BoxKey const&) const = default;
};
struct BoxKeyHash {
    std::size_t operator()(BoxKey const& key) const
    {
        std::size_t hash = std::hash<void const*> {}(key.element);
        hash = hash * 31 + std::hash<void const*> {}(key.style);
        hash = hash * 31 + std::hash<float> {}(key.containing_width);
        hash = hash * 31 + (key.options.content_width ? std::hash<float> {}(*key.options.content_width) : 3u);
        hash = hash * 31 + (key.options.content_height ? std::hash<float> {}(*key.options.content_height) : 5u);
        return hash;
    }
};
struct KeptBox {
    Box fragment;
    float x;
    float y;
    HeightsRead heights;
    // Kept across layouts: the document's style clock at the layout that
    // made it, and the anonymous boxes' styles its fragments point at.
    std::uint32_t stamp = 0;
    std::vector<std::shared_ptr<ComputedStyle const>> owned {};
};

}

struct LayoutCache::Impl {
    std::unordered_map<BoxKey, KeptBox, BoxKeyHash> boxes;
    std::unordered_map<IntrinsicKey, KeptIntrinsic, IntrinsicKeyHash> intrinsics;
};

LayoutCache::LayoutCache()
    : m_impl(std::make_unique<Impl>())
{
}
LayoutCache::~LayoutCache() = default;
LayoutCache::LayoutCache(LayoutCache&&) noexcept = default;
LayoutCache& LayoutCache::operator=(LayoutCache&&) noexcept = default;

void LayoutCache::clear()
{
    m_impl->boxes.clear();
    m_impl->intrinsics.clear();
}

void LayoutCache::drop(std::span<dom::Element const* const> elements)
{
    if (elements.empty() || m_impl->boxes.empty())
        return;
    // The elements and every box around them: a box's layout holds theirs.
    std::unordered_set<dom::Element const*> gone;
    for (dom::Element const* element : elements) {
        for (dom::Node const* node = element; node; node = dom::flat_parent(*node)) {
            if (!node->is_element())
                continue;
            if (!gone.insert(static_cast<dom::Element const*>(node)).second)
                break;
        }
    }
    std::erase_if(m_impl->boxes, [&](auto const& entry) { return gone.contains(entry.first.element); });
    std::erase_if(m_impl->intrinsics, [&](auto const& entry) { return gone.contains(entry.first.element); });
}

namespace {

struct Layouter {
    css::StyleMap const& styles;
    // The faces each style resolved to, looked up once per style.
    mutable std::unordered_map<ComputedStyle const*, text::FontStack const*> fonts;
    ImageMap const* images = nullptr;
    ControlStates const* controls = nullptr;
    // What each object and embed represents, from the realm of the document;
    // null for a document laid out without one.
    EmbeddedStates const* embedded = nullptr;
    float device_scale = 1; // device px per CSS px, for the sizes layout owns
    // A flex item's content height at a width, remembered: an item is
    // measured before it is placed, and an item that is itself a flex
    // container measures its own items each time, so without this a chain
    // of nested containers costs two to the power of its depth.
    mutable std::map<std::tuple<dom::Element const*, float, float, int>, float> measured_heights;

    // Absolutely positioned boxes wait for their containing block — the
    // nearest positioned ancestor, else the initial one — to finish, then
    // are placed in its padding box: one list per positioned ancestor being
    // laid out (the root's first), and the fixed ones for the viewport.
    struct OutOfFlow {
        dom::Element const* element = nullptr;
        ComputedStyle const* style = nullptr;
        bool static_known = false; // where the box would have been in flow
        // The edge its content would have started at: the left in a
        // left-to-right static-position containing block, the right in a
        // right-to-left one. One coordinate rather than two, so a scratch
        // layout that moves afterwards shifts it without having to know
        // which edge it is holding.
        float static_start = 0;
        bool static_rtl = false;
        float static_y = 0;
        unsigned serial = 0; // the record's order among all records made
        // Which box of the element this is: its own, or the ::before or
        // ::after it generates — each is a box of its own to place.
        std::uint8_t generated = 0;
        // The positioned inline box that is this box's containing block
        // (CSS 2.1 §10.1), when the nearest positioned box around it is an
        // inline one: the box is placed in the room between that box's
        // first and last pieces, found once the lines are laid out.
        dom::Element const* inline_holder = nullptr;
        // A grid container that is this box's containing block gives it the
        // grid area its placement names instead of the padding box; an edge
        // the placement leaves auto keeps the padding box's (css-grid-2 §9).
        std::optional<float> area_left;
        std::optional<float> area_right;
        std::optional<float> area_top;
        std::optional<float> area_bottom;
        // What `normal` aligns to in a position-area (css-anchor-position-1
        // §3.1.1): toward the anchor, or over it.
        std::optional<std::uint8_t> area_place_x;
        std::optional<std::uint8_t> area_place_y;
        // All three tracks of an axis: `normal` centres the box on the anchor.
        bool area_anchor_center_x = false;
        bool area_anchor_center_y = false;
        // A child of a grid container stands, while its insets are auto,
        // as the sole item of an area whose edges are the container's
        // content edges, and is aligned in it by its own self-alignment
        // (css-grid-2 §10.6, css-align-3 §5.4): that content box, in the
        // same coordinates as the static position, and the container's
        // axes: which page axis is its inline one, and at which end of
        // each its start is.
        bool static_area_known = false;
        float static_area_left = 0;
        float static_area_top = 0;
        float static_area_right = 0;
        float static_area_bottom = 0;
        bool static_area_rtl = false; // start is the right end across the page
        bool static_area_up = false; // start is the bottom end down the page
        bool static_area_turned = false; // justify-self runs down the page
        // A flex container's child stands as its sole flex item instead
        // (css-flexbox-1 §4.1): justify-content places it along the main
        // axis, settled here as an end of the page axis that runs along
        // (`static_flex_row`: across the page), and its align-self across
        // the lines, whose flex start is the High end when
        // `static_flex_cross_reversed` (wrap-reverse) and whose writing-mode
        // start is when `static_area_up` or `static_area_rtl` says so.
        bool static_area_flex = false;
        // The area is a block container's static-position rectangle: its
        // align-items says nothing of a block-level box (css-align-3 §6.4).
        bool static_area_block = false;
        bool static_flex_row = true;
        std::uint8_t static_flex_main = 0; // a SelfPlace: Low, High or Center
        bool static_flex_cross_reversed = false;
    };

    // Where a self-aligned box goes along one physical axis, its keyword
    // read as written (css-align-3 §5.1, §6.1). Low is the axis's left or
    // top end, High its right or bottom one. `axis_reversed`: the
    // container's start is the High end (a right-to-left container across
    // the page); `item_reversed`: the box's own start is (self-start).
    enum class SelfPlace : std::uint8_t { Normal, Stretch, Low, High, Center, Baseline, LastBaseline };
    // `flex_reversed`: in a flex container's cross axis, the end flex-start
    // names, which wrap-reverse moves away from the writing mode's start.
    static SelfPlace self_place(css::AlignmentKeyword word, css::AlignItems folded, bool last,
        bool axis_reversed, bool item_reversed, std::optional<bool> flex_reversed = std::nullopt)
    {
        using K = css::AlignmentKeyword;
        SelfPlace const start = axis_reversed ? SelfPlace::High : SelfPlace::Low;
        SelfPlace const end = axis_reversed ? SelfPlace::Low : SelfPlace::High;
        bool const flex_high = flex_reversed.value_or(axis_reversed);
        switch (word) {
        case K::Normal:
        case K::Auto:
            break; // a style built in code may carry the folded value alone
        case K::Stretch:
            return SelfPlace::Stretch;
        case K::Start:
            return start;
        case K::FlexStart: // outside a flex container flex-start is start
            return flex_high ? SelfPlace::High : SelfPlace::Low;
        case K::End:
            return end;
        case K::FlexEnd:
            return flex_high ? SelfPlace::Low : SelfPlace::High;
        case K::SelfStart:
            return item_reversed ? SelfPlace::High : SelfPlace::Low;
        case K::SelfEnd:
            return item_reversed ? SelfPlace::Low : SelfPlace::High;
        case K::Left:
            return SelfPlace::Low;
        case K::Right:
            return SelfPlace::High;
        case K::Center:
        case K::AnchorCenter: // centered where there is no anchor to center on (css-anchor-position-1 §5.1)
            return SelfPlace::Center;
        case K::Baseline:
            return last ? SelfPlace::LastBaseline : SelfPlace::Baseline;
        default:
            return SelfPlace::Normal;
        }
        switch (folded) {
        case css::AlignItems::Stretch:
            return SelfPlace::Stretch;
        case css::AlignItems::FlexStart:
            return flex_high ? SelfPlace::High : SelfPlace::Low;
        case css::AlignItems::FlexEnd:
            return flex_high ? SelfPlace::Low : SelfPlace::High;
        case css::AlignItems::Center:
            return SelfPlace::Center;
        case css::AlignItems::Baseline:
            return last ? SelfPlace::LastBaseline : SelfPlace::Baseline;
        default:
            return SelfPlace::Normal;
        }
    }
    // Whether a box's own start (self-start) is at the high end of one of
    // the frame's axes: its inline start where its lines run along that
    // axis, its block start where they cross it.
    bool own_start_high(ComputedStyle const& style, bool across) const
    {
        css::WritingMode const own_mode = physical(&style)->writing_mode;
        bool const rtl = style.direction == css::Direction::Rtl;
        bool const own_vertical = css::is_vertical(own_mode);
        bool const start_right = own_vertical ? css::blocks_run_left(own_mode) : rtl;
        bool const start_bottom = own_vertical && (css::inline_runs_up(own_mode) != rtl);
        if (!css::is_vertical(frame_mode))
            return across ? start_right : start_bottom;
        return across ? start_bottom != css::inline_runs_up(frame_mode) : start_right != css::blocks_run_left(frame_mode);
    }
    // Where justify-self puts a block-level box in flow within its
    // containing block (css-align-3 §6.1.1): nothing for normal and
    // stretch, which leave it to its width and margins. A baseline is the
    // start, a last baseline the end. `unsafe` says whether it may be
    // pushed past the start when it does not fit; else it starts there.
    struct BlockPlace {
        SelfPlace place = SelfPlace::Normal;
        bool unsafe = false;
    };
    std::optional<BlockPlace> block_place(ComputedStyle const& style, BlockOptions const& options) const
    {
        if (options.content_width || options.zero_auto_margins || !is_block_level(style) || is_floating(style) || style.out_of_flow())
            return std::nullopt;
        css::AlignmentWord const& word
            = style.justify_self_word.keyword == css::AlignmentKeyword::Auto ? options.containing_justify_items : style.justify_self_word;
        SelfPlace place = self_place(word.keyword, css::AlignItems::Normal, word.last, options.containing_rtl, own_start_high(style, true));
        if (place == SelfPlace::Baseline)
            place = options.containing_rtl ? SelfPlace::High : SelfPlace::Low;
        else if (place == SelfPlace::LastBaseline)
            place = options.containing_rtl ? SelfPlace::Low : SelfPlace::High;
        if (place == SelfPlace::Normal || place == SelfPlace::Stretch)
            return std::nullopt;
        return BlockPlace { place, word.unsafe };
    }
    // How far align-content moves what a block container holds, as one,
    // down the room its height leaves over (css-align-3 §5.1.1): the one
    // subject of a distribution is at the start (space-between, stretch)
    // or in the middle (space-around, space-evenly), a baseline is the
    // start and a last baseline the end. Content that does not fit starts
    // at the start unless `unsafe` says otherwise.
    static float block_content_shift(css::AlignmentWord const& word, float free)
    {
        using K = css::AlignmentKeyword;
        if (free < 0 && !word.unsafe)
            return 0;
        switch (word.keyword) {
        case K::Center:
        case K::SpaceAround:
        case K::SpaceEvenly:
            return free / 2.0f;
        case K::End:
        case K::FlexEnd:
            return free;
        case K::Baseline:
            return word.last ? free : 0.0f;
        default:
            return 0;
        }
    }
    // The left margin edge's offset for that place in `free` room.
    static float block_place_offset(BlockPlace const& at, float free, bool containing_rtl)
    {
        if (free < 0 && !at.unsafe)
            return containing_rtl ? free : 0.0f;
        return at.place == SelfPlace::Center ? free / 2.0f : at.place == SelfPlace::High ? free : 0.0f;
    }
    mutable std::vector<std::vector<OutOfFlow>> absolute_stack;
    mutable std::vector<OutOfFlow> fixed_boxes;
    mutable unsigned next_serial = 0;
    // The styles of the anonymous boxes the specification generates around
    // misplaced content (a table around loose cells): made here, handed to
    // the LayoutResult at the end, so the fragments' pointers outlive this
    // layouter.
    mutable std::vector<std::shared_ptr<ComputedStyle const>> owned_styles;
    // The style a first letter wears when it was written inside an inline
    // box, from the pseudo-element's style and that box's: built once per
    // pair. Declared last: the layouter is initialised as an aggregate.
    mutable std::map<std::pair<ComputedStyle const*, ComputedStyle const*>,
        std::shared_ptr<ComputedStyle const>>
        first_letter_styles;
    // The mode the frame being laid out reads in, and the styles turned
    // into it — one per style and mode, with the way back for the painter.
    // Declared after the aggregate's initialisers, like the map above.
    mutable css::WritingMode frame_mode = css::WritingMode::HorizontalTb;
    // The viewport, as the fallback an orthogonal flow with no settled
    // size of its own measures itself against (§7.3).
    float viewport_inline = 0;
    float viewport_block = 0;
    mutable std::map<std::pair<ComputedStyle const*, css::WritingMode>,
        std::shared_ptr<ComputedStyle>>
        turned_styles;
    mutable std::map<ComputedStyle const*, ComputedStyle const*> physical_styles;

    // The box a list item's marker is written in (css-lists-3 §3.1, as
    // ::marker is styled by default): the item's inherited properties, its
    // text apart from the item's for bidi, as written whatever the item
    // does to its letters.
    ComputedStyle const& marker_style(ComputedStyle const& item) const
    {
        if (auto const found = marker_styles.find(&item); found != marker_styles.end())
            return *found->second;
        // ::marker's own style where rules gave it one.
        css::GeneratedBox const* const own = item.generated && item.generated->marker ? &*item.generated->marker : nullptr;
        auto style = std::make_shared<ComputedStyle>(own ? own->style : css::inherited_style(item));
        style->display = Display::Inline;
        if (!own || style->unicode_bidi == css::UnicodeBidi::Normal)
            style->unicode_bidi = css::UnicodeBidi::Isolate;
        if (!own)
            style->text_transform = {};
        owned_styles.push_back(style);
        marker_styles.emplace(&item, style.get());
        return *style;
    }

    ComputedStyle const& anonymous_style(ComputedStyle const& parent, Display display) const
    {
        auto style = std::make_shared<ComputedStyle>(css::inherited_style(parent));
        style->display = display;
        owned_styles.push_back(style);
        return *style;
    }

    // What an item on a block's first line wears (css-pseudo-4 §2.3.1): the
    // block's own text the ::first-line style itself; an inline element's,
    // its own style with the ::first-line values in the properties that
    // reach it from the block — those it holds as the block does, which is
    // how inheriting shows once styles are settled.
    // `made` keeps the variants already made, by the item's style.
    ComputedStyle const* first_line_variant(ComputedStyle const* item_style, ComputedStyle const& block_style,
        std::map<ComputedStyle const*, ComputedStyle const*>& made) const
    {
        ComputedStyle const& line = *block_style.first_line;
        if (item_style == &block_style)
            return &line;
        // An inline element's own first-line style, cascaded by the resolver.
        if (item_style->first_line && !css::is_block_container_display(item_style->display))
            return item_style->first_line.get();
        if (auto const found = made.find(item_style); found != made.end())
            return found->second;
        std::shared_ptr<ComputedStyle> const copy = owned_copy(*item_style);
        ComputedStyle const& b = block_style;
        if (item_style->font_size == b.font_size)
            copy->font_size = line.font_size;
        if (item_style->font_weight == b.font_weight)
            copy->font_weight = line.font_weight;
        if (item_style->font_style == b.font_style)
            copy->font_style = line.font_style;
        if (item_style->font_stretch == b.font_stretch)
            copy->font_stretch = line.font_stretch;
        if (item_style->font_family == b.font_family)
            copy->font_family = line.font_family;
        if (item_style->color == b.color)
            copy->color = line.color;
        if (item_style->letter_spacing == b.letter_spacing)
            copy->letter_spacing = line.letter_spacing;
        if (item_style->word_spacing == b.word_spacing)
            copy->word_spacing = line.word_spacing;
        if (item_style->text_transform == b.text_transform)
            copy->text_transform = line.text_transform;
        if (item_style->line_height == b.line_height)
            copy->line_height = line.line_height;
        made.emplace(item_style, copy.get());
        return copy.get();
    }

    // A copy of a settled style this layouter owns, for a box whose used
    // values are not what the cascade wrote — a collapsed table's borders.
    std::shared_ptr<ComputedStyle> owned_copy(ComputedStyle const& from) const
    {
        auto style = std::make_shared<ComputedStyle>(from);
        owned_styles.push_back(style);
        return style;
    }

    // In the top layer (CSS Positioned Layout 4 §3): a popover showing, unless
    // it is inside contents content-visibility: hidden skips, where it is
    // skipped with them. Its containing block is the viewport whatever its
    // ancestors contain, transform or clip, and it paints over the page.
    bool in_top_layer(dom::Element const& element) const
    {
        if (!element.popover_open())
            return false;
        for (dom::Node const* node = element.parent_or_host(); node != nullptr; node = node->parent_or_host()) {
            if (!node->is_element())
                continue;
            ComputedStyle const* const style = style_of(static_cast<dom::Element const&>(*node));
            if (style != nullptr && style->content_visibility == ComputedStyle::ContentVisibility::Hidden)
                return false;
        }
        return true;
    }

    // The inline box that is an absolutely positioned box's containing
    // block (CSS 2.1 §10.1): the nearest box around it that holds such
    // boxes — a positioned one, or one a filter and its like make hold
    // them — when that box is an inline one. The search starts at the
    // element's parent box, or at the element itself for its own ::before
    // and ::after.
    dom::Element const* inline_holder_of(dom::Element const& element, bool generated) const
    {
        for (dom::Element const* up = generated ? &element : box_parent(element); up != nullptr; up = box_parent(*up)) {
            ComputedStyle const* const style = style_of(*up);
            if (!style)
                return nullptr;
            // (A transform or a containment does not apply to an inline
            // box, and so makes none hold anything.)
            if (style->display == Display::Inline && !atomic_inline_box(*up, *style) && !shows_replaced(*up) && !drawn_whole(*up)) {
                if (holds_absolute_inline(*style))
                    return up;
                continue;
            }
            if (style->contains_absolute())
                return nullptr;
        }
        return nullptr;
    }
    static bool holds_absolute_inline(ComputedStyle const& style)
    {
        return style.positioned() || style.filter != nullptr || style.backdrop_filter != nullptr;
    }

    // The padding boxes of an inline box's pieces among what `root` holds,
    // in the order they were laid out, joined as CSS 2.1 §10.1 joins them:
    // from the first piece's start to the last piece's end.
    struct InlineHolderArea {
        bool found = false;
        float left = 0;
        float top = 0;
        float right = 0;
        float bottom = 0;
    };
    static void add_inline_holder(InlineHolderArea& area, Box const& box, dom::Element const& holder)
    {
        if (box.element == &holder && box.style && box.style->display == Display::Inline && !box.out_of_flow) {
            float const left = box.x + box.style->border_left.width;
            float const top = box.y + box.style->border_top.width;
            float const right = box.x + box.width - box.style->border_right.width;
            float const bottom = box.y + box.height - box.style->border_bottom.width;
            if (!area.found) {
                area = InlineHolderArea { true, left, top, right, bottom };
            } else {
                // The first piece gives the area its start corner, the
                // last its end corner; a piece on the same line as the one
                // before (the box broken by a change of direction) widens
                // the end instead.
                area.right = top >= area.bottom ? right : std::max(area.right, right);
                area.bottom = std::max(area.bottom, bottom);
            }
            return;
        }
        for (Box const& child : box.children)
            add_inline_holder(area, child, holder);
    }

    // Remembers an out-of-flow child for its containing block, and answers
    // with the serial of the record so a caller that is not finished with
    // the position can move it later. A scratch layout may record the same
    // element again; the last record wins.
    unsigned record_out_of_flow(dom::Element const& element, ComputedStyle const& style,
        std::optional<std::pair<float, float>> static_position, bool static_rtl = false) const
    {
        // An absolute box goes to the nearest box that holds such boxes; a
        // fixed one to the nearest that holds fixed boxes too
        // (css-transforms-1 §3, css-contain-2 §3.3), and to the viewport
        // when none does.
        std::vector<OutOfFlow>* home = &fixed_boxes;
        if (in_top_layer(element)) {
            // The viewport's, wherever it stands.
        } else if (style.position == css::Position::Fixed) {
            for (std::size_t i = std::min(absolute_stack.size(), absolute_holds_fixed.size()); i-- > 0;) {
                if (absolute_holds_fixed[i] != 0) {
                    home = &absolute_stack[i];
                    break;
                }
            }
        } else if (!absolute_stack.empty()) {
            home = &absolute_stack.back();
        }
        std::vector<OutOfFlow>& list = *home;
        OutOfFlow entry;
        entry.element = &element;
        entry.style = &style;
        if (static_position) {
            entry.static_known = true;
            entry.static_start = static_position->first;
            entry.static_rtl = static_rtl;
            entry.static_y = static_position->second;
        }
        entry.serial = next_serial++;
        if (ComputedStyle const* const own = style_of(element); own && own != &style) {
            css::GeneratedBox const* const before = before_of(own);
            css::GeneratedBox const* const after = after_of(own);
            entry.generated = before && &before->style == &style ? 1 : after && &after->style == &style ? 2 : 0;
        }
        if (style.position == css::Position::Absolute && !in_top_layer(element))
            entry.inline_holder = inline_holder_of(element, entry.generated != 0);
        for (OutOfFlow& existing : list) {
            if (existing.element == &element && existing.generated == entry.generated) {
                existing = entry;
                return entry.serial;
            }
        }
        list.push_back(entry);
        return entry.serial;
    }

    // Where an inline-level box out of the flow stands when the content
    // around it made no line at all (css-position-3 §3.5.2): at the start
    // of an empty line — the room the floats leave at that height, moved
    // by text-align, and indented when it would have been the block's
    // first line. An empty line takes no room, so the whole of the band is
    // free and the line's content stands wholly at one end of it or in the
    // middle. In a right-to-left block that start is the line's right-hand
    // end, and the box reaches back from it.
    void record_line_start(dom::Element const& element, ComputedStyle const& style,
        ComputedStyle const& block_style, float y, float content_x, float content_width,
        FloatContext const& floats, bool first_line) const
    {
        FloatContext::Band const band = floats.band_at(y, content_x, content_x + content_width);
        bool const rtl = block_style.direction == css::Direction::Rtl;
        float const indent = first_line ? resolve(block_style.text_indent, content_width) : 0.0f;
        float const left = band.left + (rtl ? 0.0f : indent);
        float const room = std::max(0.0f, band.right - band.left - indent);
        css::TextAlign align = block_style.text_align;
        if (align == css::TextAlign::Start || align == css::TextAlign::MatchParent
            || align == css::TextAlign::Justify)
            align = rtl ? css::TextAlign::Right : css::TextAlign::Left; // an empty line is a last line
        else if (align == css::TextAlign::End)
            align = rtl ? css::TextAlign::Left : css::TextAlign::Right;
        float at = left;
        if (align == css::TextAlign::Center)
            at = left + room / 2.0f;
        else if (align == css::TextAlign::Right)
            at = left + room;
        record_out_of_flow(element, style, std::make_pair(at, y), rtl);
    }

    // Gives the out-of-flow children of `container` recorded since serial
    // `since` the container's content box as the area they are aligned in
    // while their insets are auto (css-grid-2 §10.6): a grid container's,
    // once its height is settled. A ::before or ::after is recorded under
    // its owner, which is the container itself.
    void give_static_areas(dom::Element const& container, unsigned since, float left, float top, float right,
        float bottom, ComputedStyle const& style) const
    {
        bool const rtl = style.direction == css::Direction::Rtl;
        bool const flex = is_flex_container(style);
        bool const row = style.flex_direction == css::FlexDirection::Row
            || style.flex_direction == css::FlexDirection::RowReverse;
        bool const reverse = style.flex_direction == css::FlexDirection::RowReverse
            || style.flex_direction == css::FlexDirection::ColumnReverse;
        // The main axis's start: the writing mode's along a row, the top
        // down a column; a -reverse direction swaps the flex ends but not
        // the writing mode's.
        bool const main_wm_high = row && rtl;
        bool const main_flex_high = main_wm_high != reverse;
        SelfPlace main = main_flex_high ? SelfPlace::High : SelfPlace::Low;
        using K = css::AlignmentKeyword;
        switch (style.justify_content_word.keyword) {
        case K::End:
            main = main_wm_high ? SelfPlace::Low : SelfPlace::High;
            break;
        case K::Start:
            main = main_wm_high ? SelfPlace::High : SelfPlace::Low;
            break;
        case K::FlexEnd:
            main = main_flex_high ? SelfPlace::Low : SelfPlace::High;
            break;
        case K::Left:
            main = row ? SelfPlace::Low : main;
            break;
        case K::Right:
            main = row ? SelfPlace::High : main;
            break;
        case K::Center:
        case K::SpaceAround:
        case K::SpaceEvenly:
            main = SelfPlace::Center; // what a lone item's share comes to
            break;
        default:
            break; // normal, stretch, flex-start, space-between: the flex start
        }
        bool const cross_wm_high = !row && rtl;
        bool const cross_flex_high = cross_wm_high != (style.flex_wrap == css::FlexWrap::WrapReverse);
        auto const give = [&](std::vector<OutOfFlow>& list) {
            for (OutOfFlow& entry : list) {
                if (entry.serial < since || !entry.element)
                    continue;
                bool const child = entry.generated != 0 ? entry.element == &container
                                                        : box_parent(*entry.element) == &container;
                if (!child)
                    continue;
                entry.static_area_known = true;
                entry.static_area_left = left;
                entry.static_area_top = top;
                entry.static_area_right = right;
                entry.static_area_bottom = bottom;
                entry.static_area_rtl = rtl;
                entry.static_area_up = false;
                entry.static_area_turned = false;
                entry.static_area_flex = flex;
                if (flex) {
                    entry.static_flex_row = row;
                    entry.static_flex_main = static_cast<std::uint8_t>(main);
                    entry.static_flex_cross_reversed = cross_flex_high;
                    // The cross axis's writing-mode start, for start and end.
                    entry.static_area_rtl = row ? false : cross_wm_high;
                }
            }
        };
        for (std::vector<OutOfFlow>& list : absolute_stack)
            give(list);
        give(fixed_boxes);
    }

    // The static-position rectangle of a block-level box out of the flow
    // of a block container (css-position-3 §4.2): as wide as the container's
    // content box, and of no height where the box would have stood. Its
    // self-alignment places it there while its insets are auto. Inside an
    // inline box it is the point the box would have begun at, one line tall.
    void give_block_static_area(unsigned serial, float left, float right, float y, bool rtl, float height = 0) const
    {
        auto const give = [&](std::vector<OutOfFlow>& list) {
            for (OutOfFlow& entry : list) {
                if (entry.serial != serial)
                    continue;
                entry.static_area_known = true;
                entry.static_area_left = left;
                entry.static_area_right = right;
                entry.static_area_top = y;
                entry.static_area_bottom = y + height;
                entry.static_area_rtl = rtl;
                entry.static_area_block = true;
            }
        };
        for (std::vector<OutOfFlow>& list : absolute_stack)
            give(list);
        give(fixed_boxes);
    }

    // Moves the static positions recorded in the serial range [since,
    // until): a box laid out at a scratch origin and then moved (an
    // inline-block, placed once its line's baseline is known) carries the
    // static positions of the out-of-flow boxes met inside it along.
    void shift_recorded(unsigned since, unsigned until, float dx, float dy) const
    {
        auto const shift = [&](std::vector<OutOfFlow>& list) {
            for (OutOfFlow& entry : list) {
                if (entry.serial >= since && entry.serial < until && entry.static_known) {
                    entry.static_start += dx;
                    entry.static_y += dy;
                }
                if (entry.serial >= since && entry.serial < until && entry.static_area_known) {
                    entry.static_area_left += dx;
                    entry.static_area_right += dx;
                    entry.static_area_top += dy;
                    entry.static_area_bottom += dy;
                }
            }
        };
        for (std::vector<OutOfFlow>& list : absolute_stack)
            shift(list);
        shift(fixed_boxes);
    }

    // Moves a box and everything in it: its own data, and its children by
    // their links, without walking into them.
    static void shift_fragment(Box& fragment, float dx, float dy)
    {
        shift_own(fragment, dx, dy);
        for (BoxLink& child : fragment.children.links())
            child.shift(dx, dy);
        for (BoxLink& child : fragment.skipped.links())
            child.shift(dx, dy);
    }
    static void shift_fragment(Fragment& fragment, float dx, float dy)
    {
        shift_own(fragment, dx, dy);
        for (Fragment& child : fragment.children)
            shift_fragment(child, dx, dy);
        for (Fragment& child : fragment.skipped)
            shift_fragment(child, dx, dy);
    }

    // Takes out of a list the entries marked from `first` on, keeping the
    // rest in the order they were in. `taken` is one flag per entry from
    // `first` to the end. A list is compacted once, after everything that
    // reads it by index has finished, because every removal moves the
    // entries after it.
    template <typename T>
    static void compact(std::vector<T>& list, std::size_t first, std::vector<bool> const& taken)
    {
        std::size_t keep = first;
        for (std::size_t i = first; i < list.size(); ++i) {
            if (taken[i - first])
                continue;
            if (keep != i)
                list[keep] = std::move(list[i]);
            ++keep;
        }
        list.resize(keep);
    }

    // A box's transform, once its size is known (css-transforms-2 §7). A
    // matrix that only moves the box along the page moves it here, with
    // everything in it; any other stays on the fragment, for the painter,
    // the pointer and the scripts that measure.
    // `containing_width` is what the box's padding is a percentage of, for
    // a transform measured in the content box.
    static css::Matrix4 transform_matrix(FragmentData const& box, ComputedStyle const& style, float containing_width)
    {
        css::Transforms const& transforms = *style.transforms;
        bool const turned = (transforms.frame & css::Transforms::frame_turned) != 0;
        auto width = static_cast<double>(turned ? box.height : box.width);
        auto height = static_cast<double>(turned ? box.width : box.height);
        // The reference box (css-transforms-1 §6.1): the border box, or
        // the content box when transform-box names it — as fill-box does
        // for a box that is not a shape.
        bool const content_box = transforms.box == css::TransformBox::ContentBox || transforms.box == css::TransformBox::FillBox;
        if (!content_box || turned)
            return transforms.matrix(width, height);
        auto const left = static_cast<double>(style.border_left.width + resolve(style.padding_left, containing_width));
        auto const top = static_cast<double>(style.border_top.width + resolve(style.padding_top, containing_width));
        auto const right = static_cast<double>(style.border_right.width + resolve(style.padding_right, containing_width));
        auto const bottom = static_cast<double>(style.border_bottom.width + resolve(style.padding_bottom, containing_width));
        width = std::max(0.0, width - left - right);
        height = std::max(0.0, height - top - bottom);
        return css::Matrix4::translation(left, top) * transforms.matrix(width, height) * css::Matrix4::translation(-left, -top);
    }

    static void apply_transform(Box& box, ComputedStyle const& style, float containing_width)
    {
        css::Transforms const& transforms = *style.transforms;
        bool const turned = (transforms.frame & css::Transforms::frame_turned) != 0;
        css::Matrix4 const matrix = transform_matrix(box, style, containing_width);
        if (matrix.is_translation_2d()) {
            auto const dx = static_cast<float>(matrix.m[3][0]);
            auto const dy = static_cast<float>(matrix.m[3][1]);
            if (turned) {
                // A page offset turns with the page: its block part runs
                // backwards when the lines stack towards the left.
                shift_fragment(box, (transforms.frame & css::Transforms::frame_up) != 0 ? -dy : dy,
                    (transforms.frame & css::Transforms::frame_left) != 0 ? -dx : dx);
            } else {
                shift_fragment(box, dx, dy);
            }
            return;
        }
        box.transform = std::make_shared<css::PlaneTransform const>(css::PlaneTransform::of(matrix));
        box.back_hidden = transforms.backface_hidden && matrix.shows_back();
    }

    // perspective (css-transforms-2 §9): a box with one shows its child
    // boxes that are turned or moved out of its plane as from that far in
    // front of it, looking at perspective-origin. Applied once the page is
    // laid out and every box is where it stays: the child's matrix is its
    // own with the parent's perspective in front, about the origin as the
    // child sees it.
    static void give_perspective(Fragment& within, dom::Element const& parent, double depth, double origin_x, double origin_y)
    {
        for (Fragment& child : within.children) {
            bool const anonymous = !child.element || child.element == &parent;
            if (anonymous) {
                give_perspective(child, parent, depth, origin_x, origin_y);
                continue;
            }
            if (!child.style || !child.style->transformed() || dom::flat_parent(*child.element) != &parent)
                continue;
            css::Transforms const& transforms = *child.style->transforms;
            if ((transforms.frame & css::Transforms::frame_turned) != 0)
                continue;
            css::Matrix4 const own = transform_matrix(child, *child.style, within.width);
            // A move along the page was made when the box was laid out,
            // and stays in the page's plane: perspective changes nothing
            // of it.
            if (own.is_translation_2d())
                continue;
            double const x = origin_x - static_cast<double>(child.x);
            double const y = origin_y - static_cast<double>(child.y);
            css::Matrix4 const seen = css::Matrix4::translation(x, y) * css::Matrix4::perspective(depth)
                * css::Matrix4::translation(-x, -y) * own;
            child.transform = std::make_shared<css::PlaneTransform const>(css::PlaneTransform::of(seen));
            child.back_hidden = transforms.backface_hidden && seen.shows_back();
        }
    }
    static void apply_perspectives(Fragment& box)
    {
        if (box.element && box.style && box.style->perspective) {
            css::Transforms const initial;
            css::Transforms const& transforms = box.style->transforms ? *box.style->transforms : initial;
            give_perspective(box, *box.element, static_cast<double>(*box.style->perspective),
                static_cast<double>(box.x) + transforms.perspective_origin_x.resolve(static_cast<double>(box.width)),
                static_cast<double>(box.y) + transforms.perspective_origin_y.resolve(static_cast<double>(box.height)));
        }
        for (Fragment& child : box.children)
            apply_perspectives(child);
        for (Fragment& child : box.skipped)
            apply_perspectives(child);
    }

    // Marks a laid-out box as positioned when its style says so — it paints
    // in the positioned layer, is a stacking context with a z-index or an
    // opacity below one, and a relative one is shifted by its offsets. Called
    // once the flow has read the box's bottom, since the shift is not flow.
    static void mark_positioned(Box& box, ComputedStyle const& style, float containing_width,
        bool cb_rtl = false, std::optional<float> containing_height = std::nullopt)
    {
        if (style.transformed()) {
            apply_transform(box, style, containing_width);
            box.stacking_context = true;
        }
        // An effect that composites the box as one unit makes it a stacking
        // context whether or not it is positioned.
        box.stacking_context = box.stacking_context || style.effects_stack();
        if (!style.positioned())
            return;
        box.positioned = true;
        box.z_index = style.z_index.value_or(0);
        // A fixed or sticky box is one always (css-position-3 §6.1), as
        // every engine makes it.
        box.stacking_context = box.stacking_context || style.z_index.has_value() || style.effects_stack()
            || style.position == css::Position::Fixed || style.position == css::Position::Sticky;
        if (style.position == css::Position::Relative)
            shift_fragment(box, relative_dx(style, containing_width, cb_rtl), relative_dy(style, containing_height));
    }

    // A relatively positioned box's shift: left, else the negative of
    // right; top, else the negative of bottom (percentages of the
    // containing block's width horizontally, and of its height vertically
    // when that height is definite — a percentage of a height that depends
    // on the content counts as auto, which is zero). With both offsets written the
    // pair is over-constrained and one is ignored — the right when the
    // containing block reads left to right, the left when it reads the
    // other way (§9.4.3).
    static float relative_dx(ComputedStyle const& style, float containing_width, bool cb_rtl = false)
    {
        bool const has_left = !style.left.is_auto();
        bool const has_right = !style.right.is_auto();
        if (has_left && (!has_right || !cb_rtl))
            return resolve(style.left, containing_width);
        if (has_right)
            return -resolve(style.right, containing_width);
        return 0;
    }

    static float relative_dy(ComputedStyle const& style, std::optional<float> containing_height = std::nullopt)
    {
        auto const px = [&containing_height](LengthPercent const& length) {
            if (length.kind == LengthPercent::Kind::Px)
                return length.value;
            return containing_height ? resolve(length, *containing_height) : 0.0f;
        };
        if (!style.top.is_auto())
            return px(style.top);
        if (!style.bottom.is_auto())
            return -px(style.bottom);
        return 0;
    }

    // Lays the collected out-of-flow boxes out against their containing
    // block's padding box and adds them to `parent` as positioned children.
    // `cb_rtl` is the direction of the containing block itself. That is a
    // different box from the one a static position was recorded against —
    // the box was written inside one block and is placed against another —
    // which is why the two cannot share a flag.
    // `viewport`: the containing block is the viewport's, where a fixed
    // box stays put as the page scrolls; one held by a box of the page
    // moves with that box as any absolute one does.
    // Where a box stands in the tree, as the child indices from the root
    // down, each after the child's `order` where its parent is a flex or
    // grid container (css-flexbox-1 §5.4: items paint in order-modified
    // document order): a ::before before its owner's children, an ::after
    // after them.
    std::vector<long> tree_key(OutOfFlow const& box) const
    {
        std::vector<long> key;
        if (!box.element)
            return key;
        for (dom::Node const* at = box.element;;) {
            dom::Node const* const up = dom::flat_parent(*at);
            if (!up)
                break;
            long index = 0;
            for (dom::Node const* child : dom::flat_children(*up)) {
                if (child == at)
                    break;
                ++index;
            }
            long order = 0;
            if (up->is_element() && at->is_element()) {
                ComputedStyle const* const up_style = style_of(static_cast<dom::Element const&>(*up));
                ComputedStyle const* const at_style = style_of(static_cast<dom::Element const&>(*at));
                if (up_style && at_style && !at_style->out_of_flow()
                    && (is_flex_container(*up_style) || is_grid_container(*up_style)))
                    order = at_style->order; // an item's; a box out of the flow is none
            }
            key.push_back(index);
            key.push_back(order);
            at = up;
        }
        std::reverse(key.begin(), key.end());
        if (box.generated == 1)
            key.push_back(-1);
        else if (box.generated == 2)
            key.push_back(std::numeric_limits<long>::max());
        return key;
    }

    // --- Anchor positioning (css-anchor-position-1) ------------------------------------

    // A box that is an anchor, where it was laid out.
    struct AnchorBox {
        std::string name;
        float x = 0;
        float y = 0;
        float width = 0;
        float height = 0;
        dom::Element const* element = nullptr;
        ComputedStyle const* style = nullptr;
        // The boxes that scroll between it and the box the anchors were
        // gathered under, outermost first; null when none does.
        std::shared_ptr<std::vector<dom::Element const*> const> scrollers;
        bool fixed = false; // in a box held to the viewport
    };
    using AnchorBoxes = std::vector<AnchorBox>;

    // The anchors among what `root` holds, in tree order (the last of a
    // name is the one it names, §2.1): what a box placed in it can anchor
    // to, the box's containing block being `root`.
    static AnchorBoxes anchor_boxes(Box const& root)
    {
        AnchorBoxes found;
        std::vector<dom::Element const*> scrollers;
        for (Box const& child : root.children)
            add_anchor_boxes(found, child, scrollers, false);
        return found;
    }

    // The same of one box and what it holds: a box out of the flow, once
    // placed, is an anchor to the ones after it.
    static void add_anchor_boxes(AnchorBoxes& found, Box const& box, std::vector<dom::Element const*>& scrollers, bool fixed)
    {
        fixed = fixed || box.fixed;
        if (box.element && box.style && box.style->anchor && !box.style->anchor->names.empty()) {
            auto const between = scrollers.empty() ? nullptr : std::make_shared<std::vector<dom::Element const*> const>(scrollers);
            for (std::string const& name : box.style->anchor->names)
                found.push_back({ name, box.x, box.y, box.width, box.height, box.element, box.style, between, fixed });
        }
        bool const scrolls = box.element && box.style && box.style->overflow_applies && css::scrolls(box.style->overflow_x);
        if (scrolls)
            scrollers.push_back(box.element);
        for (Box const& child : box.children)
            add_anchor_boxes(found, child, scrollers, fixed);
        if (scrolls)
            scrollers.pop_back();
    }

    // Whether a style's insets, sizes or margins ask an anchor anything.
    static bool reads_anchor(ComputedStyle const& s)
    {
        for (LengthPercent const* length : { &s.top, &s.right, &s.bottom, &s.left, &s.width, &s.height, &s.min_width, &s.max_width,
                 &s.min_height, &s.max_height, &s.margin_top, &s.margin_right, &s.margin_bottom, &s.margin_left }) {
            if (length->kind == LengthPercent::Kind::Math && css::expression_reads_anchor(length->expression))
                return true;
        }
        return false;
    }

    // The side of the page — 0 top, 1 right, 2 bottom, 3 left — where a
    // writing mode's block axis starts, and its inline axis.
    static int block_start_side(css::WritingMode mode) { return !css::is_vertical(mode) ? 0 : css::blocks_run_left(mode) ? 1 : 3; }
    static int inline_start_side(css::WritingMode mode, bool rtl)
    {
        if (!css::is_vertical(mode))
            return rtl ? 1 : 3;
        return css::inline_runs_up(mode) != rtl ? 2 : 0;
    }

    // What a positioned box asks its anchors while it is placed: the
    // answers to anchor() and anchor-size() in the frame the page is laid
    // out in, the position area made of its default anchor.
    class AnchorPlacing final : public css::AnchorAnswers {
    public:
        AnchorPlacing(Layouter const& layouter, OutOfFlow const& box, AnchorBoxes const* anchors, float cb_x, float cb_y, float cb_width,
            float cb_height, bool cb_rtl)
            : m_layouter(layouter)
            , m_box(box)
            , m_anchors(anchors)
            , m_cb_x(cb_x)
            , m_cb_y(cb_y)
            , m_cb_width(cb_width)
            , m_cb_height(cb_height)
            , m_cb_rtl(cb_rtl)
        {
        }
        // The inset being read: 0 top, 1 right, 2 bottom, 3 left; else a
        // size or a margin, which says nothing of a side.
        mutable int side = -1;
        // 0 for none, 1 across, 2 down: the axis of the property read.
        mutable int axis = 0;
        // The style the box is being placed by: its own, or a fallback's.
        mutable ComputedStyle const* placed_style = nullptr;
        // The writing mode of the block that contains the box: what the
        // flow-relative words of anchor(), anchor-size() and position-area
        // mean (the `self` ones go by the box's own).
        css::WritingMode cb_mode = css::WritingMode::HorizontalTb;
        // Whether the containing block scrolls along each of the frame's
        // axes: what overflows its end there can be scrolled to.
        bool cb_scrolls_across = false;
        bool cb_scrolls_down = false;
        css::WritingMode own_mode() const { return m_layouter.physical(placed_style ? placed_style : m_box.style)->writing_mode; }
        bool own_rtl() const { return (placed_style ? placed_style : m_box.style)->direction == css::Direction::Rtl; }
        // Whether a mode's start along one of the frame's axes is at that
        // axis's high end in the frame.
        bool start_high(bool across, css::WritingMode mode, bool rtl) const
        {
            bool const turned = css::is_vertical(m_layouter.frame_mode);
            bool const x_axis = across != turned;
            int const block = block_start_side(mode);
            int const starts_at = ((block == 1 || block == 3) == x_axis) ? block : inline_start_side(mode, rtl);
            bool const high_on_page = starts_at == 1 || starts_at == 2;
            bool const frame_flips = turned && (x_axis ? css::blocks_run_left(m_layouter.frame_mode) : css::inline_runs_up(m_layouter.frame_mode));
            return high_on_page != frame_flips;
        }
        // The anchor the box follows as it is scrolled, and how far that
        // anchor stood from where the layout has it when the box was last
        // placed afresh (css-anchor-position-1 §3.4, the remembered scroll
        // offset): it answers from there.
        mutable dom::Element const* shifted = nullptr;
        mutable float shift_x = 0;
        mutable float shift_y = 0;
        float x_of(AnchorBox const& target) const { return target.x + (target.element == shifted ? shift_x : 0.0f); }
        float y_of(AnchorBox const& target) const { return target.y + (target.element == shifted ? shift_y : 0.0f); }

        AnchorBox const* anchor(std::string const& name) const
        {
            if (!m_anchors)
                return nullptr;
            std::string const& wanted = name.empty() ? css::anchor_style_of(placed_style ? *placed_style : *m_box.style).position_anchor : name;
            if (wanted.empty() || wanted == "none")
                return nullptr;
            for (auto it = m_anchors->rbegin(); it != m_anchors->rend(); ++it) {
                if (it->name != wanted || it->element == m_box.element || !acceptable(*it))
                    continue;
                return &*it;
            }
            return nullptr;
        }

        // An inset in px from its containing block's edge, or nullopt for
        // auto: written so, or an anchor() that cannot answer.
        std::optional<float> inset(LengthPercent const& length, float base, int which) const
        {
            if (length.is_auto())
                return std::nullopt;
            side = which;
            axis = which % 2 == 0 ? 2 : 1;
            static_cast<void>(css::anchor_failed());
            float const value = resolve(length, base);
            bool const failed = css::anchor_failed();
            side = -1;
            if (failed)
                return std::nullopt;
            return value;
        }

        std::optional<float> answer(css::AnchorQuery const& query, bool size) const override
        {
            AnchorBox const* const target = anchor(query.name);
            if (!target)
                return std::nullopt;
            bool const vertical_frame = css::is_vertical(m_layouter.frame_mode);
            if (size) {
                using Size = css::AnchorQuery::Size;
                Size wanted = query.size;
                if (wanted == Size::None) {
                    if (axis == 0)
                        return std::nullopt;
                    return axis == 1 ? target->width : target->height;
                }
                // Width and height are the page's; the frame may be turned.
                if (wanted == Size::Width)
                    return vertical_frame ? target->height : target->width;
                if (wanted == Size::Height)
                    return vertical_frame ? target->width : target->height;
                // The anchor's size along an axis of a writing mode, read off the page.
                bool const self = wanted == Size::SelfBlock || wanted == Size::SelfInline;
                bool const block = wanted == Size::Block || wanted == Size::SelfBlock;
                bool const page_width = css::is_vertical(self ? own_mode() : cb_mode) == block;
                return page_width != vertical_frame ? target->width : target->height;
            }
            if (side < 0)
                return std::nullopt;
            bool const across = side == 1 || side == 3;
            bool const far = side == 1 || side == 2;
            float const low = across ? x_of(*target) : y_of(*target);
            float const extent = across ? target->width : target->height;
            using Side = css::AnchorQuery::Side;
            Side named = query.side;
            // A physical side, turned into the frame's.
            if (vertical_frame && (named == Side::Top || named == Side::Right || named == Side::Bottom || named == Side::Left)) {
                bool const up = css::inline_runs_up(m_layouter.frame_mode);
                bool const leftward = css::blocks_run_left(m_layouter.frame_mode);
                switch (named) {
                case Side::Top: named = up ? Side::Right : Side::Left; break;
                case Side::Bottom: named = up ? Side::Left : Side::Right; break;
                case Side::Right: named = leftward ? Side::Top : Side::Bottom; break;
                default: named = leftward ? Side::Bottom : Side::Top; break;
                }
            }
            std::optional<float> edge;
            bool const start_high = this->start_high(across, cb_mode, m_cb_rtl);
            bool const self_high = this->start_high(across, own_mode(), own_rtl());
            switch (named) {
            case Side::Top:
                if (across)
                    return std::nullopt;
                edge = low;
                break;
            case Side::Bottom:
                if (across)
                    return std::nullopt;
                edge = low + extent;
                break;
            case Side::Left:
                if (!across)
                    return std::nullopt;
                edge = low;
                break;
            case Side::Right:
                if (!across)
                    return std::nullopt;
                edge = low + extent;
                break;
            case Side::Start: edge = start_high ? low + extent : low; break;
            case Side::End: edge = start_high ? low : low + extent; break;
            case Side::SelfStart: edge = self_high ? low + extent : low; break;
            case Side::SelfEnd: edge = self_high ? low : low + extent; break;
            case Side::Center: edge = low + extent / 2; break;
            case Side::Inside: edge = far ? low + extent : low; break;
            case Side::Outside: edge = far ? low : low + extent; break;
            case Side::Percent: {
                float const fraction = query.percent / 100.0f;
                edge = start_high ? low + extent * (1 - fraction) : low + extent * fraction;
                break;
            }
            }
            float const cb_low = across ? m_cb_x : m_cb_y;
            float const cb_high = cb_low + (across ? m_cb_width : m_cb_height);
            return far ? cb_high - *edge : *edge - cb_low;
        }

        // The centre of the default anchor on one axis, for anchor-center.
        std::optional<float> default_center(bool across) const
        {
            AnchorBox const* const target = anchor({});
            if (!target)
                return std::nullopt;
            return across ? x_of(*target) + target->width / 2 : y_of(*target) + target->height / 2;
        }

        // position-area (§3.1): the area of the grid the default anchor
        // makes of the containing block becomes the box's, and `normal`
        // aligns it toward the anchor.
        void area(OutOfFlow& box, ComputedStyle const& s) const
        {
            css::PositionArea const& area = css::anchor_style_of(s).area;
            if (area.none())
                return;
            AnchorBox const* const unmoved = anchor({});
            if (!unmoved)
                return;
            AnchorBox moved = *unmoved;
            moved.x = x_of(*unmoved);
            moved.y = y_of(*unmoved);
            AnchorBox const* const target = &moved;
            bool const vertical_frame = css::is_vertical(m_layouter.frame_mode);
            // The tracks each axis of the page takes: 0 the low side (left,
            // top), 1 the anchor, 2 the high side.
            struct Read {
                int axis = 0; // 1 the page's x, 2 its y, 0 either
                int from = 0;
                int to = 2;
            };
            css::WritingMode const own = own_mode();
            bool const self_rtl = own_rtl();
            auto const opposite = [](int of) { return (of + 2) % 4; };
            // One keyword; `slot` is its place in a pair, where a bare
            // start or end names the block axis first and the inline second.
            auto const read = [&](std::string_view w, int slot) -> Read {
                if (w == "center")
                    return { 0, 1, 1 };
                if (w == "span-all")
                    return { 0, 0, 2 };
                bool const span = w.starts_with("span-");
                if (span)
                    w.remove_prefix(5);
                auto const toward = [&](int at) -> Read {
                    bool const low = at == 0 || at == 3;
                    int const page_axis = at == 1 || at == 3 ? 1 : 2;
                    if (span)
                        return low ? Read { page_axis, 0, 1 } : Read { page_axis, 1, 2 };
                    return low ? Read { page_axis, 0, 0 } : Read { page_axis, 2, 2 };
                };
                if (w == "top")
                    return toward(0);
                if (w == "right")
                    return toward(1);
                if (w == "bottom")
                    return toward(2);
                if (w == "left")
                    return toward(3);
                bool const self = w.starts_with("self-");
                if (self)
                    w.remove_prefix(5);
                css::WritingMode const mode = self ? own : cb_mode;
                int const block = block_start_side(mode);
                int const inline_side = inline_start_side(mode, self ? self_rtl : m_cb_rtl);
                bool const start = w.ends_with("start");
                int at = block;
                if (w.starts_with("x-"))
                    at = block == 1 || block == 3 ? block : inline_side;
                else if (w.starts_with("y-"))
                    at = block == 0 || block == 2 ? block : inline_side;
                else if (w.starts_with("inline-"))
                    at = inline_side;
                else if (!w.starts_with("block-"))
                    at = slot == 0 ? block : inline_side;
                return toward(start ? at : opposite(at));
            };
            int page_x[2] = { 0, 2 };
            int page_y[2] = { 0, 2 };
            auto const put = [&](Read const& range) {
                int (&tracks)[2] = range.axis == 1 ? page_x : page_y;
                tracks[0] = range.from;
                tracks[1] = range.to;
            };
            auto const bare = [](std::string_view w) {
                if (w.starts_with("span-"))
                    w.remove_prefix(5);
                return w == "start" || w == "end" || w == "self-start" || w == "self-end";
            };
            int const cb_block_axis = css::is_vertical(cb_mode) ? 1 : 2;
            if (area.second.empty()) {
                Read first = read(area.first, 0);
                if (bare(area.first)) {
                    // Both axes: the block one and the inline one.
                    put(first);
                    put(read(area.first, 1));
                } else if (first.axis == 0) {
                    first.axis = 1;
                    put(first);
                    first.axis = 2;
                    put(first);
                } else {
                    put(first);
                }
            } else {
                Read first = read(area.first, 0);
                Read second = read(area.second, 1);
                if (first.axis == 0 && second.axis == 0) {
                    first.axis = cb_block_axis;
                    second.axis = 3 - cb_block_axis;
                } else if (first.axis == 0) {
                    first.axis = 3 - second.axis;
                } else if (second.axis == 0) {
                    second.axis = 3 - first.axis;
                }
                put(first);
                put(second);
            }
            // Into the frame: turned, its across is the page's y, and an
            // axis the frame runs backwards has its tracks the other way.
            int across[2] = { page_x[0], page_x[1] };
            int down[2] = { page_y[0], page_y[1] };
            if (vertical_frame) {
                auto const turn = [](int const (&tracks)[2], bool flipped, int (&into)[2]) {
                    into[0] = flipped ? 2 - tracks[1] : tracks[0];
                    into[1] = flipped ? 2 - tracks[0] : tracks[1];
                };
                turn(page_y, css::inline_runs_up(m_layouter.frame_mode), across);
                turn(page_x, css::blocks_run_left(m_layouter.frame_mode), down);
            }
            // The grid's outer lines are the containing block's edges, moved
            // out to hold an anchor that reaches past them (§3.1).
            float const lines_x[4] = { std::min(m_cb_x, target->x), target->x, target->x + target->width,
                std::max(m_cb_x + m_cb_width, target->x + target->width) };
            float const lines_y[4] = { std::min(m_cb_y, target->y), target->y, target->y + target->height,
                std::max(m_cb_y + m_cb_height, target->y + target->height) };
            box.area_left = lines_x[across[0]];
            box.area_right = lines_x[across[1] + 1];
            box.area_top = lines_y[down[0]];
            box.area_bottom = lines_y[down[1] + 1];
            auto const place = [](int const (&tracks)[2]) {
                SelfPlace const toward = tracks[0] == 0 && tracks[1] <= 1 ? SelfPlace::High
                    : tracks[0] >= 1 && tracks[1] == 2 && !(tracks[0] == 0) ? SelfPlace::Low
                                                                              : SelfPlace::Center;
                if (tracks[0] == 1 && tracks[1] == 1)
                    return static_cast<std::uint8_t>(SelfPlace::Center);
                if (tracks[0] == 0 && tracks[1] == 2)
                    return static_cast<std::uint8_t>(SelfPlace::Center);
                return static_cast<std::uint8_t>(toward);
            };
            box.area_place_x = place(across);
            box.area_place_y = place(down);
            box.area_anchor_center_x = across[0] == 0 && across[1] == 2;
            box.area_anchor_center_y = down[0] == 0 && down[1] == 2;
        }

    private:
        // §2.1's acceptable anchor: not the box itself or inside it.
        bool acceptable(AnchorBox const& candidate) const
        {
            for (dom::Node const* node = candidate.element; node != nullptr; node = node->parent()) {
                if (node == m_box.element)
                    return false;
            }
            return true;
        }

        Layouter const& m_layouter;
        OutOfFlow const& m_box;
        AnchorBoxes const* m_anchors;
        float m_cb_x;
        float m_cb_y;
        float m_cb_width;
        float m_cb_height;
        bool m_cb_rtl;
    };

    // What a box's fallbacks are, written out: the list, the order, and what
    // each @position-try rule it names sets. A last successful option stands
    // while this does.
    static std::string try_signature(css::AnchorStyle const& anchoring)
    {
        std::string text = std::to_string(static_cast<int>(anchoring.try_order));
        auto const length = [&text](LengthPercent const& value) {
            text += ' ' + std::to_string(static_cast<int>(value.kind)) + ':' + std::to_string(value.value) + ':' + std::to_string(value.expression);
        };
        for (std::size_t i = 0; i < anchoring.fallbacks.size(); ++i) {
            css::AnchorStyle::Fallback const& fallback = anchoring.fallbacks[i];
            text += '|' + fallback.name + '/' + fallback.area.text() + '/';
            for (std::uint8_t const tactic : fallback.order)
                text += static_cast<char>('a' + tactic);
            ComputedStyle const* const rule = i < anchoring.tries.size() ? anchoring.tries[i].get() : nullptr;
            if (!rule)
                continue;
            for (LengthPercent const* value : { &rule->top, &rule->right, &rule->bottom, &rule->left, &rule->width, &rule->height, &rule->min_width,
                     &rule->max_width, &rule->min_height, &rule->max_height, &rule->margin_top, &rule->margin_right, &rule->margin_bottom,
                     &rule->margin_left })
                length(*value);
            css::AnchorStyle const& of_rule = css::anchor_style_of(*rule);
            text += ' ' + of_rule.position_anchor + ' ' + of_rule.area.text() + ' ' + std::to_string(static_cast<int>(rule->align_self_word.keyword)) + ' '
                + std::to_string(static_cast<int>(rule->justify_self_word.keyword));
        }
        return text;
    }

    // A fallback's style (§4.2): its @position-try rule's, or the box's own,
    // flipped as its tactics say, or with its position area.
    // Both styles are the page's own, not a frame's; `cb_mode` and `cb_rtl`
    // are the containing block's, which is whose block and inline axes the
    // tactics flip.
    std::shared_ptr<ComputedStyle const> fallback_style(ComputedStyle const& from, ComputedStyle const& own,
        css::AnchorStyle::Fallback const& fallback, css::WritingMode cb_mode, bool cb_rtl) const
    {
        auto made = std::make_shared<ComputedStyle>(from);
        // The rule may name another anchor or area; the rest of what the
        // box says of anchors is its own.
        css::PositionArea const rule_area = css::anchor_style_of(from).area;
        std::string const rule_anchor = css::anchor_style_of(from).position_anchor;
        made->anchor = own.anchor;
        css::edit_anchor_style(*made, [&](css::AnchorStyle& s) {
            s.area = rule_area;
            s.position_anchor = rule_anchor;
        });
        if (!fallback.area.none()) {
            css::edit_anchor_style(*made, [&](css::AnchorStyle& s) { s.area = fallback.area; });
            return made;
        }
        bool const vertical = css::is_vertical(cb_mode);
        using Side = css::AnchorQuery::Side;
        auto const flip_length = [](LengthPercent length, std::function<css::AnchorQuery(css::AnchorQuery)> const& change) {
            if (length.kind == LengthPercent::Kind::Math)
                length.expression = css::expression_with_queries(length.expression, change);
            return length;
        };
        // Which axis of the page a word of a position area names — 1 its x,
        // 2 its y, 0 either — as the word stands in its slot of the pair.
        css::WritingMode const own_mode = own.writing_mode;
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
            css::WritingMode const mode = self ? own_mode : cb_mode;
            if (w.starts_with("x-"))
                return 1;
            if (w.starts_with("y-"))
                return 2;
            bool const block = w.starts_with("block-") || (!w.starts_with("inline-") && slot == 0);
            return css::is_vertical(mode) == block ? 1 : 2;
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
            bool const swap_y = tactic == css::AnchorStyle::flip_y || (tactic == css::AnchorStyle::flip_block && !vertical)
                || (tactic == css::AnchorStyle::flip_inline && vertical);
            bool const swap_x = tactic == css::AnchorStyle::flip_x || (tactic == css::AnchorStyle::flip_inline && !vertical)
                || (tactic == css::AnchorStyle::flip_block && vertical);
            if (swap_y || swap_x) {
                auto const change = [swap_x, swap_y](css::AnchorQuery query) {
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
                auto const flip_place = [](css::AlignmentKeyword& word, css::AlignItems& items) {
                    if (word == css::AlignmentKeyword::Start || word == css::AlignmentKeyword::SelfStart || word == css::AlignmentKeyword::FlexStart
                        || word == css::AlignmentKeyword::Left) {
                        word = css::AlignmentKeyword::End;
                        items = css::AlignItems::FlexEnd;
                    } else if (word == css::AlignmentKeyword::End || word == css::AlignmentKeyword::SelfEnd || word == css::AlignmentKeyword::FlexEnd
                        || word == css::AlignmentKeyword::Right) {
                        word = css::AlignmentKeyword::Start;
                        items = css::AlignItems::FlexStart;
                    }
                };
                // align-self runs along the box's block axis, justify-self
                // along its inline one.
                bool const align_is_y = !css::is_vertical(own_mode);
                if (swap_y)
                    align_is_y ? flip_place(made->align_self_word.keyword, made->align_self) : flip_place(made->justify_self_word.keyword, made->justify_self);
                if (swap_x)
                    align_is_y ? flip_place(made->justify_self_word.keyword, made->justify_self) : flip_place(made->align_self_word.keyword, made->align_self);
                // The area too: each word that names a flipped axis.
                css::PositionArea area = css::anchor_style_of(*made).area;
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
                    css::edit_anchor_style(*made, [&](css::AnchorStyle& s) { s.area = area; });
                }
            }
            if (tactic == css::AnchorStyle::flip_start) {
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
                if (css::AlignmentKeyword& word = made->justify_self_word.keyword;
                    word == css::AlignmentKeyword::Left || word == css::AlignmentKeyword::Right) {
                    bool const at_end = (word == css::AlignmentKeyword::Right) != cb_rtl;
                    word = at_end ? css::AlignmentKeyword::End : css::AlignmentKeyword::Start;
                    made->justify_self = at_end ? css::AlignItems::FlexEnd : css::AlignItems::FlexStart;
                }
                std::swap(made->align_self, made->justify_self);
                std::swap(made->align_self_word, made->justify_self_word);
                auto const change = [&to](css::AnchorQuery query) {
                    static constexpr Side sides[4] = { Side::Top, Side::Right, Side::Bottom, Side::Left };
                    for (int side = 0; side < 4; ++side) {
                        if (query.side == sides[side]) {
                            query.side = sides[to[side]];
                            break;
                        }
                    }
                    using Size = css::AnchorQuery::Size;
                    if (query.size == Size::Width)
                        query.size = Size::Height;
                    else if (query.size == Size::Height)
                        query.size = Size::Width;
                    return query;
                };
                for (LengthPercent* length : { &made->top, &made->left, &made->bottom, &made->right, &made->width, &made->height })
                    *length = flip_length(*length, change);
                // The area's two words name the other axis each.
                css::PositionArea area = css::anchor_style_of(*made).area;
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
                    css::edit_anchor_style(*made, [&](css::AnchorStyle& s) { s.area = area; });
                }
            }
        }
        return made;
    }

    void place_out_of_flow(std::vector<OutOfFlow> const& unordered, float outer_x, float outer_y, float outer_width,
        float outer_height, Box& parent, int list_depth, bool cb_rtl, bool viewport = false) const
    {
        // Laid out, and so painted, in the tree's order — not the order
        // they were met in: a grid or flex container meets its own
        // out-of-flow children before the ones inside its items.
        std::vector<OutOfFlow const*> boxes;
        boxes.reserve(unordered.size());
        for (OutOfFlow const& box : unordered)
            boxes.push_back(&box);
        if (boxes.size() > 1) {
            std::vector<std::pair<std::vector<long>, OutOfFlow const*>> keyed;
            keyed.reserve(boxes.size());
            for (OutOfFlow const* box : boxes)
                keyed.emplace_back(tree_key(*box), box);
            std::stable_sort(keyed.begin(), keyed.end(),
                [](auto const& a, auto const& b) { return a.first < b.first; });
            for (std::size_t i = 0; i < keyed.size(); ++i)
                boxes[i] = keyed[i].second;
        }
        // The boxes of the page laid out so far that are anchors, by name:
        // what anchor() and position-area read (css-anchor-position-1 §2).
        std::optional<AnchorBoxes> anchors;
        std::optional<Edges> scrollable;
        // The containing block's own writing mode, whichever frame it is laid out in.
        css::WritingMode const cb_mode = parent.style ? physical(parent.style)->writing_mode : frame_mode;
        for (OutOfFlow const* const box_at : boxes) {
            OutOfFlow const& box = *box_at;
            if (box.style->display == Display::TableColumn)
                continue; // a column box renders nothing, positioned or not
            bool const anchored = box.style->anchor || reads_anchor(*box.style);
            if (anchored && !anchors)
                anchors = anchor_boxes(parent);
            // A box with a default anchor whose containing block scrolls is
            // placed in all that block scrolls over, not its padding box
            // alone (css-anchor-position-1 §2, the scrollable containing
            // block).
            float in_x = outer_x;
            float in_y = outer_y;
            float in_width = outer_width;
            float in_height = outer_height;
            if (box.inline_holder) {
                InlineHolderArea area;
                for (Box const& child : parent.children)
                    add_inline_holder(area, child, *box.inline_holder);
                if (area.found) {
                    in_x = area.left;
                    in_y = area.top;
                    in_width = std::max(0.0f, area.right - area.left);
                    in_height = std::max(0.0f, area.bottom - area.top);
                }
            }
            if (anchored && parent.style && parent.style->overflow_applies && css::scrolls(parent.style->overflow_x)) {
                AnchorPlacing const asking(*this, box, &*anchors, outer_x, outer_y, outer_width, outer_height, cb_rtl);
                if (asking.anchor({})) {
                    if (!scrollable)
                        scrollable = scrollable_block(parent, outer_x, outer_y, outer_width, outer_height, cb_rtl);
                    in_x = scrollable->left;
                    in_y = scrollable->top;
                    in_width = scrollable->width();
                    in_height = scrollable->height();
                }
            }
            AnchorPlacing placing(*this, box, anchored ? &*anchors : nullptr, in_x, in_y, in_width, in_height, cb_rtl);
            placing.cb_mode = cb_mode;
            auto const scrolls = [](css::Overflow overflow) { return overflow != css::Overflow::Visible && overflow != css::Overflow::Clip; };
            placing.cb_scrolls_across = parent.style && scrolls(parent.style->overflow_x);
            placing.cb_scrolls_down = parent.style && scrolls(parent.style->overflow_y);
            // The option it stands in keeps the scroll offset it was placed
            // afresh at; another is placed at where things are scrolled now
            // (§3.4's anchor recalculation points). -1 is its own styles.
            std::optional<dom::Element::AnchorRemembered> const before
                = anchored && laid_out_scrolls && box.generated == 0 ? box.element->anchor_remembered : std::nullopt;
            auto const offset_of = [&before](int option) { return before && before->option == option ? &*before : nullptr; };
            int option = -1;
            std::optional<PlacedOutOfFlow> placed = place_one(box, *box.style, placing, in_x, in_y, in_width, in_height, list_depth,
                cb_rtl, viewport, offset_of(-1));
            if (!placed)
                continue;
            if (anchored)
                ++anchored_placed;
            // When it overflows, the fallbacks it names are tried in turn
            // (§4.2), each from its own style; the first that fits is taken.
            css::AnchorStyle const& anchoring = css::anchor_style_of(*box.style);
            // Which of them fits may be another once its anchor is scrolled.
            if (placed->fragment.anchor_follow
                && (placed->fragment.anchor_follow->placed || !anchoring.fallbacks.empty() || (anchoring.visibility & css::AnchorStyle::no_overflow) != 0)) {
                FragmentData::AnchorFollow const& follow = *placed->fragment.anchor_follow;
                scroll_placed.page = scroll_placed.page || follow.page != 0;
                for (dom::Element const* const scroller : follow.scrollers) {
                    if (std::find(scroll_placed.scrollers.begin(), scroll_placed.scrollers.end(), scroller) == scroll_placed.scrollers.end())
                        scroll_placed.scrollers.push_back(scroller);
                }
            }
            if (!anchoring.fallbacks.empty()) {
                // One of its fallbacks, tried.
                auto const try_one = [&](std::size_t i) -> std::optional<PlacedOutOfFlow> {
                    std::shared_ptr<ComputedStyle const> const rule = i < anchoring.tries.size() ? anchoring.tries[i] : nullptr;
                    // Made of the page's own styles, then turned into the frame.
                    ComputedStyle const& own = *physical(box.style);
                    std::shared_ptr<ComputedStyle const> const candidate
                        = fallback_style(rule ? *rule : own, own, anchoring.fallbacks[i], cb_mode, cb_rtl);
                    if (!candidate)
                        return std::nullopt;
                    owned_styles.push_back(candidate);
                    AnchorPlacing trying(*this, box, &*anchors, in_x, in_y, in_width, in_height, cb_rtl);
                    trying.cb_mode = cb_mode;
                    trying.cb_scrolls_across = placing.cb_scrolls_across;
                    trying.cb_scrolls_down = placing.cb_scrolls_down;
                    return place_one(box, turned(*candidate), trying, in_x, in_y, in_width, in_height, list_depth, cb_rtl, viewport,
                        offset_of(static_cast<int>(i)));
                };
                // The option it last fit in is kept while it still fits, and
                // is the one it takes when none does (§4.2's last successful
                // position option): -1 is its own styles.
                std::string signature = try_signature(anchoring);
                std::optional<dom::Element::LastTry> const& last = box.element->last_try;
                bool const remembered = box.generated == 0 && last && last->signature == signature && last->option >= 0
                    && static_cast<std::size_t>(last->option) < anchoring.fallbacks.size();
                bool settled = false;
                std::optional<PlacedOutOfFlow> last_placed;
                if (remembered) {
                    last_placed = try_one(static_cast<std::size_t>(last->option));
                    if (last_placed && !last_placed->overflows) {
                        placed = std::move(last_placed);
                        option = last->option;
                        settled = true;
                    }
                }
                if (!settled && placed->overflows) {
                    std::vector<std::pair<std::size_t, PlacedOutOfFlow>> fitting;
                    for (std::size_t i = 0; i < anchoring.fallbacks.size(); ++i) {
                        std::optional<PlacedOutOfFlow> tried = try_one(i);
                        if (tried && !tried->overflows) {
                            fitting.emplace_back(i, std::move(*tried));
                            if (anchoring.try_order == css::AnchorStyle::TryOrder::Normal)
                                break;
                        }
                    }
                    if (!fitting.empty()) {
                        // position-try-order: the one with the most room that way.
                        std::size_t best = 0;
                        for (std::size_t i = 1; i < fitting.size(); ++i) {
                            float const room = order_room(anchoring.try_order, fitting[i].second);
                            if (room > order_room(anchoring.try_order, fitting[best].second))
                                best = i;
                        }
                        option = static_cast<int>(fitting[best].first);
                        placed = std::move(fitting[best].second);
                    } else if (last_placed) {
                        option = last->option;
                        placed = std::move(last_placed);
                    }
                }
                if (box.generated == 0)
                    try_candidates.push_back({ box.element, { option, std::move(signature) }, !placed->overflows });
            }
            if (placed->overflows && (anchoring.visibility & css::AnchorStyle::no_overflow) != 0)
                placed->fragment.back_hidden = true;
            if (anchored && laid_out_scrolls && box.generated == 0) {
                // Placed afresh — its first box, or another option — it
                // remembers where things were scrolled to.
                if (placed->fragment.anchor_follow) {
                    if (!before || before->option != option)
                        box.element->anchor_remembered = dom::Element::AnchorRemembered { placed->scrolled_x, placed->scrolled_y, option };
                    anchors_remembered.push_back(box.element);
                } else {
                    box.element->anchor_remembered.reset();
                }
            }
            parent.children.push_back(std::move(placed->fragment));
            if (anchors) {
                std::vector<dom::Element const*> scrollers;
                add_anchor_boxes(*anchors, parent.children.back(), scrollers, false);
            }
        }
    }

    // A box out of the flow as one style places it: the fragment, and
    // whether its margin box overflows the room its insets leave it.
    struct PlacedOutOfFlow {
        Box fragment;
        bool overflows = false;
        float room_width = 0;
        float room_height = 0;
        // How far the scrollers its anchor is in stood as it was placed.
        float scrolled_x = 0;
        float scrolled_y = 0;
    };

    static float order_room(css::AnchorStyle::TryOrder order, PlacedOutOfFlow const& placed)
    {
        using O = css::AnchorStyle::TryOrder;
        return order == O::MostWidth || order == O::MostInlineSize ? placed.room_width
            : order == O::MostHeight || order == O::MostBlockSize  ? placed.room_height
                                                                   : 0.0f;
    }

    // A style with every anchor function worked out (css-anchor-position-1
    // §2.2, §3.1): a length where the anchor answers or a fallback stands
    // in, and the property's initial value — auto, which is none to a
    // maximum — where neither does. `record` is what each came to, by the
    // page's own property whichever way the frame is turned.
    ComputedStyle const& settle_anchors(ComputedStyle const& from, AnchorPlacing const& placing, float cb_width, float cb_height,
        std::shared_ptr<css::AnchorSettled const>& record) const
    {
        if (!reads_anchor(from))
            return from;
        using L = LengthPercent ComputedStyle::*;
        static constexpr L fields[14] = { &ComputedStyle::top, &ComputedStyle::right, &ComputedStyle::bottom, &ComputedStyle::left,
            &ComputedStyle::width, &ComputedStyle::height, &ComputedStyle::min_width, &ComputedStyle::max_width, &ComputedStyle::min_height,
            &ComputedStyle::max_height, &ComputedStyle::margin_top, &ComputedStyle::margin_right, &ComputedStyle::margin_bottom,
            &ComputedStyle::margin_left };
        int page_property[14];
        for (int i = 0; i < 14; ++i)
            page_property[i] = i;
        if (frame_mode != css::WritingMode::HorizontalTb) {
            ComputedStyle probe;
            for (int i = 0; i < 14; ++i)
                probe.*fields[i] = LengthPercent::px(static_cast<float>(i));
            ComputedStyle turned_probe = probe;
            turn_style(turned_probe, probe, frame_mode);
            for (int i = 0; i < 14; ++i)
                page_property[i] = static_cast<int>((turned_probe.*fields[i]).value);
        }
        auto made = std::make_shared<ComputedStyle>(from);
        auto values = std::make_shared<css::AnchorSettled>();
        for (int i = 0; i < 14; ++i) {
            LengthPercent const& length = from.*fields[i];
            if (length.kind != LengthPercent::Kind::Math || !css::expression_reads_anchor(length.expression))
                continue;
            bool const across = i == 1 || i == 3 || i == 4 || i == 6 || i == 7 || i == 11 || i == 13;
            placing.side = i < 4 ? i : -1;
            placing.axis = across ? 1 : 2;
            static_cast<void>(css::anchor_failed());
            bool const of_height = i < 4 ? !across : (i == 5 || i == 8 || i == 9);
            float const value = resolve(length, of_height ? cb_height : cb_width);
            bool const failed = css::anchor_failed();
            auto const bit = static_cast<std::uint16_t>(1u << page_property[i]);
            values->asked |= bit;
            if (failed)
                values->failed |= bit;
            else
                values->px[page_property[i]] = value;
            (*made).*fields[i] = failed ? LengthPercent::auto_value() : LengthPercent::px(value);
        }
        placing.side = -1;
        placing.axis = 0;
        physical_styles.emplace(made.get(), physical(&from));
        owned_styles.push_back(made);
        record = std::move(values);
        return *made;
    }

    std::optional<PlacedOutOfFlow> place_one(OutOfFlow const& given, ComputedStyle const& unsettled, AnchorPlacing& placing, float outer_x,
        float outer_y, float outer_width, float outer_height, int list_depth, bool cb_rtl, bool viewport,
        dom::Element::AnchorRemembered const* remembered = nullptr) const
    {
        OutOfFlow box = given;
        placing.placed_style = &unsettled;
        // Following its default anchor as that is scrolled (§3.4): along
        // each axis where a position area, an anchor-center or an inset's
        // anchor() of that anchor places it. The box is laid out against
        // the anchor where its scrollers stood at the offset `remembered`
        // (where they stand now when there is none), and moved by how far
        // they have gone since: `followed_*`, in the frame, which is what
        // decides whether it fits and how far an overflow is brought back.
        std::shared_ptr<FragmentData::AnchorFollow> follow;
        float followed_x = 0;
        float followed_y = 0;
        float remembered_x = 0; // the remembered offset as a move of the anchor, in the frame
        float remembered_y = 0;
        ScrollOffset scrolled_now;
        placing.shifted = nullptr;
        placing.shift_x = placing.shift_y = 0;
        if (AnchorBox const* const followed = placing.anchor({})) {
            // The page's scroll comes between a box held to the viewport
            // and an anchor that is not, either way round.
            bool const held = viewport && unsettled.position == css::Position::Fixed;
            int const with_page = held == followed->fixed ? 0 : held ? 1 : -1;
            if (followed->scrollers || with_page != 0) {
                auto const asks = [&](LengthPercent const& inset) {
                    bool found = false;
                    if (inset.kind == LengthPercent::Kind::Math) {
                        css::expression_queries(inset.expression, [&](css::AnchorQuery const& query, bool size) {
                            if (size)
                                return;
                            AnchorBox const* const asked = placing.anchor(query.name);
                            found = found || (asked && asked->element == followed->element);
                        });
                    }
                    return found;
                };
                css::AnchorStyle const& anchoring = css::anchor_style_of(unsettled);
                bool const area = !anchoring.area.none();
                bool const across = area || asks(unsettled.left) || asks(unsettled.right)
                    || (unsettled.justify_self_word.keyword == css::AlignmentKeyword::AnchorCenter && unsettled.left.is_auto() && unsettled.right.is_auto());
                bool const down = area || asks(unsettled.top) || asks(unsettled.bottom)
                    || (unsettled.align_self_word.keyword == css::AlignmentKeyword::AnchorCenter && unsettled.top.is_auto() && unsettled.bottom.is_auto());
                if (across || down) {
                    bool const turned = css::is_vertical(frame_mode);
                    follow = std::make_shared<FragmentData::AnchorFollow>();
                    if (followed->scrollers)
                        follow->scrollers = *followed->scrollers;
                    follow->page = static_cast<std::int8_t>(with_page);
                    follow->across = turned ? down : across;
                    follow->down = turned ? across : down;
                    follow->anchor = followed->element;
                    follow->hides = (anchoring.visibility & css::AnchorStyle::anchors_visible) != 0;
                    // Where it is put depends on more than the anchor's place.
                    follow->placed = area || unsettled.justify_self_word.keyword == css::AlignmentKeyword::AnchorCenter
                        || unsettled.align_self_word.keyword == css::AlignmentKeyword::AnchorCenter;
                    if (laid_out_scrolls) {
                        ScrollOffset total { static_cast<float>(with_page) * laid_out_scrolls->page.x,
                            static_cast<float>(with_page) * laid_out_scrolls->page.y };
                        if (laid_out_scrolls->boxes) {
                            for (dom::Element const* const scroller : follow->scrollers) {
                                auto const at = laid_out_scrolls->boxes->find(scroller);
                                if (at != laid_out_scrolls->boxes->end()) {
                                    total.x += at->second.x;
                                    total.y += at->second.y;
                                }
                            }
                        }
                        scrolled_now = total;
                        ScrollOffset const then = remembered ? ScrollOffset { remembered->x, remembered->y } : total;
                        // A scroll offset as how far the anchor has moved, in the frame.
                        auto const moved = [&](ScrollOffset const& offset, float& x, float& y) {
                            float const page_dx = follow->across ? -offset.x : 0.0f;
                            float const page_dy = follow->down ? -offset.y : 0.0f;
                            x = !turned ? page_dx : css::inline_runs_up(frame_mode) ? -page_dy : page_dy;
                            y = !turned ? page_dy : css::blocks_run_left(frame_mode) ? -page_dx : page_dx;
                        };
                        float now_x = 0;
                        float now_y = 0;
                        moved(total, now_x, now_y);
                        moved(then, remembered_x, remembered_y);
                        followed_x = now_x - remembered_x;
                        followed_y = now_y - remembered_y;
                        placing.shifted = followed->element;
                        placing.shift_x = remembered_x;
                        placing.shift_y = remembered_y;
                    }
                }
            }
        }
        placing.area(box, unsettled);
        css::AnchorAnswers const* const answers_before = css::anchor_answers();
        css::set_anchor_answers(&placing);
        struct Restore {
            css::AnchorAnswers const* before;
            ~Restore() { css::set_anchor_answers(before); }
        } const restore { answers_before };
        std::shared_ptr<css::AnchorSettled const> settled;
        ComputedStyle const& s = settle_anchors(unsettled, placing,
            std::max(0.0f, box.area_right.value_or(outer_x + outer_width) - box.area_left.value_or(outer_x)),
            std::max(0.0f, box.area_bottom.value_or(outer_y + outer_height) - box.area_top.value_or(outer_y)), settled);
        {
            // The padding box of the box that contains it — or, inside a
            // grid, the area its placement named, edge by edge.
            float const cb_x = box.area_left.value_or(outer_x);
            float const cb_y = box.area_top.value_or(outer_y);
            float const cb_width = std::max(0.0f, box.area_right.value_or(outer_x + outer_width) - cb_x);
            float const cb_height = std::max(0.0f, box.area_bottom.value_or(outer_y + outer_height) - cb_y);
            float const margin_left = resolve(s.margin_left, cb_width);
            float const margin_right = resolve(s.margin_right, cb_width);
            float const margin_top = resolve(s.margin_top, cb_width);
            float const margin_bottom = resolve(s.margin_bottom, cb_width);
            float const horizontal_edges = resolve(s.padding_left, cb_width) + resolve(s.padding_right, cb_width)
                + s.border_left.width + s.border_right.width;
            // An inset whose anchor() cannot answer is auto (§2.2).
            std::optional<float> const inset_left = placing.inset(s.left, cb_width, 3);
            std::optional<float> const inset_right = placing.inset(s.right, cb_width, 1);
            std::optional<float> const inset_top = placing.inset(s.top, cb_height, 0);
            std::optional<float> const inset_bottom = placing.inset(s.bottom, cb_height, 2);
            // Inside a position area an inset left auto is none at all (§3.1).
            bool const in_position_area = !css::anchor_style_of(s).area.none() && box.area_left.has_value();
            bool const has_left = inset_left.has_value() || (in_position_area && s.left.is_auto() && false);
            bool const has_right = inset_right.has_value();
            bool const has_top = inset_top.has_value();
            bool const has_bottom = inset_bottom.has_value();
            float const left = inset_left.value_or(0);
            float const right = inset_right.value_or(0);
            float const top = inset_top.value_or(0);
            float const bottom = inset_bottom.value_or(0);
            placing.axis = 0;

            // The content width: as written; stretched between two offsets;
            // else shrink-to-fit within what the offsets leave. A replaced
            // box keeps its own size either way (§10.3.8, §10.6.5): the
            // offsets place it, they do not stretch it.
            BlockOptions options;
            options.own_context = true;
            options.zero_auto_margins = true;
            options.containing_height = cb_height; // definite for an absolutely positioned box
            bool const replaced = shows_replaced(*box.element);
            // Whether the two offsets settle the size between them. When
            // they do not — a written width, a content keyword, or a
            // replaced box that keeps its own — the three values cannot all
            // hold and §10.3.7's over-constrained rule decides instead.
            // A self-alignment that names a place (css-align-3 §6.1.2,
            // §6.2.2) leaves the box its fit-content size and puts it there
            // in what the offsets leave; normal and stretch fill that room.
            auto const names_place = [](css::AlignmentWord const& word) {
                return word.keyword != css::AlignmentKeyword::Auto && word.keyword != css::AlignmentKeyword::Normal
                    && word.keyword != css::AlignmentKeyword::Stretch && word.keyword != css::AlignmentKeyword::AnchorCenter
                    && word.keyword != css::AlignmentKeyword::Legacy;
            };
            bool const placed_across = has_left && has_right && names_place(s.justify_self_word);
            bool const placed_down = has_top && has_bottom && names_place(s.align_self_word);
            // A table is as large as what it holds between two offsets,
            // and fills the room only when told to stretch.
            bool const table_box = s.display == Display::Table || s.display == Display::InlineTable;
            bool const fills_across = table_box ? s.justify_self_word.keyword == css::AlignmentKeyword::Stretch : !placed_across;
            bool const fills_down = table_box ? s.align_self_word.keyword == css::AlignmentKeyword::Stretch : !placed_down;
            bool const stretched_across
                = has_left && has_right && s.width.is_auto() && !replaced && !s.width.is_content_size() && fills_across;
            float const vertical_edges = resolve(s.padding_top, cb_width) + resolve(s.padding_bottom, cb_width)
                + s.border_top.width + s.border_bottom.width;
            // A content keyword (fit-content, min-, max-content) sizes it
            // from its content, as across: the offsets place it.
            bool const stretched_down
                = s.height.is_auto() && !s.height.is_content_size() && has_top && has_bottom && !replaced && fills_down;
            // The height two offsets settle is known before the width is:
            // an aspect ratio, and what is inside, read it.
            std::optional<float> const settled_height = stretched_down
                ? std::optional(std::max(0.0f, cb_height - top - bottom - margin_top - margin_bottom - vertical_edges))
                : std::nullopt;
            if (s.width.is_auto() && !replaced) {
                // A content keyword is a definite width, so two offsets do
                // not stretch the box: it takes its content's size and the
                // over-constrained side gives way (§10.3.7).
                if (stretched_across) {
                    options.content_width = std::max(0.0f,
                        cb_width - left - right - margin_left - margin_right - horizontal_edges);
                } else if (settled_height && s.aspect_ratio.ratio > 0 && !s.width.is_content_size()) {
                    // The width its ratio makes of that height (css-sizing-4 §5.1).
                    float const width = sizes_border_box(s)
                        ? (*settled_height + vertical_edges) * s.aspect_ratio.ratio - horizontal_edges
                        : *settled_height * s.aspect_ratio.ratio;
                    options.content_width = clamp_width(s, std::max(0.0f, width), cb_width, horizontal_edges);
                } else {
                    float const available = std::max(0.0f, cb_width - left - right - margin_left - margin_right);
                    struct Settled {
                        std::optional<std::pair<dom::Element const*, float>>& slot;
                        std::optional<std::pair<dom::Element const*, float>> saved;
                        ~Settled() { slot = saved; }
                    } const settled_scope { settled_height_of, settled_height_of };
                    if (settled_height && box.generated == 0)
                        settled_height_of = std::pair { box.element, *settled_height };
                    FloatWidth const measure = float_width(*box.element, s, available);
                    if (measure.shrink)
                        options.content_width = *measure.shrink;
                }
            }
            // A replaced box keeps its own size between two offsets, unless
            // it is told to stretch (css-align-3 §6.1.2, §6.2.2): then it
            // fills the room, and a side not stretched follows its ratio.
            if (replaced && has_left && has_right && s.width.is_auto() && s.justify_self_word.keyword == css::AlignmentKeyword::Stretch) {
                options.content_width = std::max(0.0f, cb_width - left - right - margin_left - margin_right - horizontal_edges);
                options.stretched_width = true;
            }
            if (replaced && has_top && has_bottom && s.height.is_auto() && s.align_self_word.keyword == css::AlignmentKeyword::Stretch) {
                options.content_height = std::max(0.0f, cb_height - top - bottom - margin_top - margin_bottom - vertical_edges);
                options.stretched_height = true;
            }
            if (!s.height.is_auto() && s.height.kind == LengthPercent::Kind::Percent && cb_height > 0)
                options.content_height = clamp_height(s,
                    as_content_size(s, s.height.value / 100.0f * cb_height, vertical_edges), cb_height,
                    vertical_edges);
            if (settled_height)
                options.content_height = *settled_height;

            // Where the box would have stood in flow — but a box laid out
            // in a grid area starts at that area's corner, wherever its
            // flow position would have been.
            bool const in_area_across = box.area_left.has_value() || box.area_right.has_value();
            bool const in_area_down = box.area_top.has_value() || box.area_bottom.has_value();
            bool const static_across = box.static_known && !in_area_across;
            // The start of an area is its right edge in a right-to-left grid.
            bool const static_rtl = static_across ? box.static_rtl : in_area_across && cb_rtl;
            float const static_start = static_across ? box.static_start : static_rtl ? cb_x + cb_width : cb_x;
            float const static_y = box.static_known && !in_area_down ? box.static_y : cb_y;
            // Laid out at x = 0 first, then moved: a right-anchored box needs its width.
            FloatContext own_floats;
            // `stretch` in a position area fills the area (css-anchor-position-1 §3.1.1).
            if (in_position_area && !replaced) {
                if (s.width.is_auto() && !s.width.is_content_size() && s.justify_self_word.keyword == css::AlignmentKeyword::Stretch && !has_left && !has_right)
                    options.content_width = std::max(0.0f, cb_width - margin_left - margin_right - horizontal_edges);
                if (s.height.is_auto() && !s.height.is_content_size() && s.align_self_word.keyword == css::AlignmentKeyword::Stretch && !has_top && !has_bottom)
                    options.content_height = std::max(0.0f, cb_height - margin_top - margin_bottom - vertical_edges);
            }
            Box fragment = layout_block(*box.element, s, 0, 0, cb_width, list_depth, own_floats, options);
            fragment.anchored = settled;
            if (std::optional<float> const lowest = own_floats.lowest_bottom())
                fragment.height = std::max(fragment.height, *lowest - fragment.y);
            float x;
            if (has_left && has_right && !stretched_across) {
                // Both offsets written, and a width the offsets did not
                // settle (§10.3.7): auto margins take the room that is
                // left, split when both are auto. With neither auto the
                // three cannot all hold, and the one that gives way is the
                // offset the content runs towards — the right in a
                // left-to-right containing block, the left in a
                // right-to-left one. A split that would go negative gives
                // its room to the same end.
                float const free = cb_width - left - right - fragment.width;
                bool const auto_left = s.margin_left.is_auto();
                bool const auto_right = s.margin_right.is_auto();
                float left_margin = margin_left;
                bool ignore_left = false;
                if (auto_left && auto_right)
                    left_margin = free >= 0 ? free / 2.0f : (cb_rtl ? free : 0.0f);
                else if (auto_left)
                    left_margin = free - margin_right;
                else if (!auto_right)
                    ignore_left = cb_rtl;
                x = ignore_left ? cb_x + cb_width - right - margin_right - fragment.width
                                : cb_x + left + left_margin;
            } else if (has_left) {
                x = cb_x + left + margin_left;
            } else if (has_right) {
                x = cb_x + cb_width - right - margin_right - fragment.width;
            } else {
                // Neither offset written: the box stands where it would
                // have been, which means its start edge meets the static
                // position — and in a right-to-left block that edge is its
                // right, so the box reaches back from there.
                x = static_rtl ? static_start - margin_right - fragment.width
                               : static_start + margin_left;
            }
            float y;
            if (has_top && has_bottom && !stretched_down) {
                // Over-constrained down the page (§10.6.4): auto margins
                // take what is left, split when both are auto; else the
                // bottom gives way.
                float const free = cb_height - top - bottom - fragment.height;
                float top_margin = margin_top;
                if (s.margin_top.is_auto() && s.margin_bottom.is_auto())
                    top_margin = free >= 0 ? free / 2.0f : 0.0f;
                else if (s.margin_top.is_auto())
                    top_margin = free - margin_bottom;
                y = cb_y + top + top_margin;
            } else if (has_top) {
                y = cb_y + top + margin_top;
            } else if (has_bottom) {
                y = cb_y + cb_height - bottom - margin_bottom - fragment.height;
            } else {
                y = static_y + margin_top;
            }

            // Self-alignment (css-align-3 §5.2, §6.2). A box out of the
            // flow that was given a grid area is aligned inside it, in
            // what the offsets leave of it; a grid container's child whose
            // insets are auto in an axis is aligned in the container's
            // content box, as its sole item would be (css-grid-2 §10.6).
            // `normal` and `stretch` leave a box with an offset where the
            // offset put it, and put one with none at the start; an auto
            // margin takes the room in an area before an alignment can,
            // so it wins. A baseline that cannot be found falls back to
            // the start, or the end when the `last` word was written;
            // `safe` gives the start back to a box that does not fit.
            dom::Element const* const parent_box = box.element ? box_parent(*box.element) : nullptr;
            ComputedStyle const* const parent_style = parent_box ? style_of(*parent_box) : nullptr;
            bool const item_rtl = s.direction == css::Direction::Rtl;
            // The margin box's offset from the room's low end, or nothing
            // when the box is to keep the position it already has.
            auto const aligned_offset = [](SelfPlace place, bool safe, bool reversed, bool insets_auto,
                                            float free) -> std::optional<float> {
                SelfPlace const start = reversed ? SelfPlace::High : SelfPlace::Low;
                if (place == SelfPlace::Baseline)
                    place = start;
                else if (place == SelfPlace::LastBaseline)
                    place = reversed ? SelfPlace::Low : SelfPlace::High;
                else if (place == SelfPlace::Normal || place == SelfPlace::Stretch) {
                    if (!insets_auto)
                        return std::nullopt;
                    place = start;
                }
                if (safe && free < 0)
                    place = start;
                if (place == SelfPlace::Center)
                    return free / 2.0f;
                return place == SelfPlace::High ? free : 0.0f;
            };
            // One of the two self-alignments, along a physical axis whose
            // start is at its High end when `reversed`: self-start reads
            // the box's own direction against its container's.
            bool const parent_rtl = parent_style && parent_style->direction == css::Direction::Rtl;
            // Placed by its own self-alignment in what two offsets leave:
            // the margin box's offset from the low end of that room.
            auto const placed_along = [&](bool justify, bool reversed, float free) {
                css::AlignmentWord const& word = justify ? s.justify_self_word : s.align_self_word;
                SelfPlace const place = self_place(word.keyword, justify ? s.justify_self : s.align_self, word.last, reversed, own_start_high(s, justify));
                return aligned_offset(place, word.safe, reversed, false, free);
            };
            auto const along = [&](bool justify, bool reversed, bool insets_auto, float free,
                                   bool honor_safe = true) {
                bool const own = (justify ? s.justify_self_word.keyword : s.align_self_word.keyword) != css::AlignmentKeyword::Auto;
                // The parent's word for `auto`, where it has one for this
                // box: a block container's align-items is no such word.
                // Nor has an inline box any (§6.3, §6.4).
                ComputedStyle const* const items_style
                    = (!justify && box.static_area_block) || (parent_style && parent_style->display == Display::Inline) ? nullptr
                                                                                                                         : parent_style;
                css::AlignmentKeyword const word = own ? (justify ? s.justify_self_word.keyword : s.align_self_word.keyword)
                    : items_style ? (justify ? items_style->justify_items_word.keyword : items_style->align_items_word.keyword)
                                  : css::AlignmentKeyword::Normal;
                css::AlignItems const self = justify ? s.justify_self : s.align_self;
                css::AlignItems const folded = self != css::AlignItems::Auto ? self
                    : items_style ? (justify ? items_style->justify_items : items_style->align_items)
                                  : css::AlignItems::Normal;
                bool const last = justify ? s.justify_self_word.last : s.align_self_word.last;
                bool const safe = honor_safe && (justify ? s.justify_self_word.safe : s.align_self_word.safe);
                bool const item_reversed = justify ? reversed != (item_rtl != parent_rtl) : reversed;
                // In a position area `normal` leans toward the anchor (§3.1.1).
                std::optional<std::uint8_t> const area_place = justify ? box.area_place_x : box.area_place_y;
                if (area_place && (word == css::AlignmentKeyword::Normal || word == css::AlignmentKeyword::Auto))
                    return aligned_offset(static_cast<SelfPlace>(*area_place), safe, false, true, free);
                return aligned_offset(self_place(word, folded, last, reversed, item_reversed), safe, reversed,
                    insets_auto, free);
            };
            // In a flex container's static area: the main axis takes the
            // place justify-content settled, the cross axis align-self with
            // its flex start where wrap-reverse put it.
            auto const flex_along = [&](bool main, bool wm_reversed, float free) -> std::optional<float> {
                if (main) {
                    auto const place = static_cast<SelfPlace>(box.static_flex_main);
                    return place == SelfPlace::Center ? free / 2.0f : place == SelfPlace::High ? free : 0.0f;
                }
                bool const own = s.align_self_word.keyword != css::AlignmentKeyword::Auto;
                css::AlignmentKeyword const word = own ? s.align_self_word.keyword
                    : parent_style                     ? parent_style->align_items_word.keyword
                                                       : css::AlignmentKeyword::Normal;
                css::AlignItems const folded = s.align_self != css::AlignItems::Auto ? s.align_self
                    : parent_style                                                   ? parent_style->align_items
                                                                                     : css::AlignItems::Normal;
                bool const flex_high = box.static_flex_cross_reversed;
                SelfPlace place = self_place(word, folded, s.align_self_word.last, wm_reversed,
                    wm_reversed != (item_rtl != parent_rtl), flex_high);
                // normal and stretch are flex-start for a box that does
                // not stretch; a baseline falls back to it as well.
                if (place == SelfPlace::Normal || place == SelfPlace::Stretch || place == SelfPlace::Baseline)
                    place = flex_high ? SelfPlace::High : SelfPlace::Low;
                return aligned_offset(place, false, flex_high, true, free);
            };
            // In a static area `safe` asks whether the box overflows the
            // block that contains it, not the area (css-position-3 §4.4):
            // the start of the area where it would, the alignment else.
            auto const safe_in = [](std::optional<float> at, float area_start, float margin_before, float size,
                                    float margin_after, bool start_high, float area_size, float cb_start,
                                    float cb_size) -> std::optional<float> {
                if (!at)
                    return at;
                float const near = area_start + *at;
                float const far = near + margin_before + size + margin_after;
                if (near >= cb_start - 0.01f && far <= cb_start + cb_size + 0.01f)
                    return at;
                return start_high ? area_size - (margin_before + size + margin_after) : 0.0f;
            };
            // The default overflow alignment of a box out of the flow
            // (css-align-3 §4.4): past the bounds of its room and its
            // containing block together, its start edge comes back to them;
            // else an end edge past them comes back until the start meets
            // them. `start_high`: the start is the high end.
            auto const held_in = [](float edge, float size, float room_low, float room_high, float cb_low, float cb_high, bool start_high,
                                    bool end_scrolls = false) {
                float low = std::min(room_low, cb_low);
                float high = std::max(room_high, cb_high);
                // What a scroll container holds past its end can be
                // scrolled to: only its start is a bound.
                if (end_scrolls)
                    (start_high ? low : high) = start_high ? std::min(low, edge) : std::max(high, edge + size);
                if (!start_high) {
                    if (edge < low)
                        return low;
                    return edge + size > high ? std::max(low, high - size) : edge;
                }
                if (edge + size > high)
                    return high - size;
                return edge < low ? std::min(high - size, low) : edge;
            };
            // Which edges of its room are an anchor's, and move as the
            // anchor is scrolled: an inset that asks one, or a line of a
            // position area that is not the containing block's own edge.
            auto const asks_anchor = [](LengthPercent const& inset) {
                return inset.kind == LengthPercent::Kind::Math && css::expression_reads_anchor(inset.expression);
            };
            auto const apart = [](std::optional<float> const& line, float edge) { return line && std::fabs(*line - edge) > 0.01f; };
            bool const left_moves = (has_left && asks_anchor(unsettled.left)) || apart(box.area_left, outer_x);
            bool const right_moves = (has_right && asks_anchor(unsettled.right)) || apart(box.area_right, outer_x + outer_width);
            bool const top_moves = (has_top && asks_anchor(unsettled.top)) || apart(box.area_top, outer_y);
            bool const bottom_moves = (has_bottom && asks_anchor(unsettled.bottom)) || apart(box.area_bottom, outer_y + outer_height);
            bool const insets_auto_across = !has_left && !has_right;
            bool const in_static_area_across = !in_area_across && insets_auto_across && box.static_area_known;
            if (in_static_area_across) {
                float const free = box.static_area_right - box.static_area_left - margin_left - fragment.width
                    - margin_right;
                bool const justify = !box.static_area_flex && !box.static_area_turned;
                bool const safe = box.static_area_flex ? (!box.static_flex_row && s.align_self_word.safe)
                    : justify                          ? s.justify_self_word.safe
                                                       : s.align_self_word.safe;
                bool const start_high = box.static_area_flex && !box.static_flex_row ? box.static_flex_cross_reversed
                                                                                     : box.static_area_rtl;
                std::optional<float> at = box.static_area_flex
                    ? flex_along(box.static_flex_row, box.static_area_rtl, free)
                    : along(justify, box.static_area_rtl, true, free, false);
                if (safe)
                    at = safe_in(at, box.static_area_left, margin_left, fragment.width, margin_right, start_high,
                        box.static_area_right - box.static_area_left, cb_x, cb_width);
                if (at)
                    x = box.static_area_left + *at + margin_left;
            } else if (placed_across && !s.margin_left.is_auto() && !s.margin_right.is_auto()) {
                float const start = cb_x + left;
                float const room = cb_width - left - right;
                float const free = room - margin_left - fragment.width - margin_right;
                if (std::optional<float> const at = placed_along(true, cb_rtl, free)) {
                    x = start + *at + margin_left;
                    // Neither safe nor unsafe: held inside the room and the
                    // containing block together (§4.4).
                    if (!s.justify_self_word.safe && !s.justify_self_word.unsafe)
                        x = held_in(x - margin_left, margin_left + fragment.width + margin_right, start, start + room, cb_x,
                                cb_x + cb_width, cb_rtl, placing.cb_scrolls_across)
                            + margin_left;
                }
            } else if (in_area_across && !s.margin_left.is_auto() && !s.margin_right.is_auto()) {
                float const start = cb_x + (has_left ? left : 0.0f);
                float const room = cb_width - (has_left ? left : 0.0f) - (has_right ? right : 0.0f);
                float const free = room - margin_left - fragment.width - margin_right;
                if (std::optional<float> const at = along(true, cb_rtl, insets_auto_across, free)) {
                    x = start + *at + margin_left;
                    if (in_position_area && !s.justify_self_word.safe)
                        x = held_in(x - margin_left + followed_x, margin_left + fragment.width + margin_right,
                                start + (left_moves ? followed_x : 0.0f), start + room + (right_moves ? followed_x : 0.0f), outer_x,
                                outer_x + outer_width, cb_rtl)
                            - followed_x + margin_left;
                }
            }
            bool const insets_auto_down = !has_top && !has_bottom;
            bool const in_static_area_down = !in_area_down && insets_auto_down && box.static_area_known;
            if (in_static_area_down) {
                float const free = box.static_area_bottom - box.static_area_top - margin_top - fragment.height
                    - margin_bottom;
                bool const justify = !box.static_area_flex && box.static_area_turned;
                bool const safe = box.static_area_flex ? (box.static_flex_row && s.align_self_word.safe)
                    : justify                          ? s.justify_self_word.safe
                                                       : s.align_self_word.safe;
                bool const start_high = box.static_area_flex && box.static_flex_row ? box.static_flex_cross_reversed
                                                                                    : box.static_area_up;
                std::optional<float> at = box.static_area_flex
                    ? flex_along(!box.static_flex_row, box.static_area_up, free)
                    : along(justify, box.static_area_up, true, free, false);
                if (safe)
                    at = safe_in(at, box.static_area_top, margin_top, fragment.height, margin_bottom, start_high,
                        box.static_area_bottom - box.static_area_top, cb_y, cb_height);
                if (at)
                    y = box.static_area_top + *at + margin_top;
            } else if (placed_down && !s.margin_top.is_auto() && !s.margin_bottom.is_auto()) {
                float const start = cb_y + top;
                float const room = cb_height - top - bottom;
                float const free = room - margin_top - fragment.height - margin_bottom;
                if (std::optional<float> const at = placed_along(false, false, free)) {
                    y = start + *at + margin_top;
                    if (!s.align_self_word.safe && !s.align_self_word.unsafe)
                        y = held_in(y - margin_top, margin_top + fragment.height + margin_bottom, start, start + room, cb_y,
                                cb_y + cb_height, false, placing.cb_scrolls_down)
                            + margin_top;
                }
            } else if (in_area_down && !s.margin_top.is_auto() && !s.margin_bottom.is_auto()) {
                float const start = cb_y + (has_top ? top : 0.0f);
                float const room = cb_height - (has_top ? top : 0.0f) - (has_bottom ? bottom : 0.0f);
                float const free = room - margin_top - fragment.height - margin_bottom;
                if (std::optional<float> const at = along(false, false, insets_auto_down, free)) {
                    y = start + *at + margin_top;
                    if (in_position_area && !s.align_self_word.safe)
                        y = held_in(y - margin_top + followed_y, margin_top + fragment.height + margin_bottom,
                                start + (top_moves ? followed_y : 0.0f), start + room + (bottom_moves ? followed_y : 0.0f), outer_y,
                                outer_y + outer_height, false)
                            - followed_y + margin_top;
                }
            }
            // anchor-center (§5.1): centred over the anchor, in what the
            // insets leave.
            auto const unsaid = [&](bool justify) {
                css::AlignmentKeyword const word = justify ? s.justify_self_word.keyword : s.align_self_word.keyword;
                if (word == css::AlignmentKeyword::Normal)
                    return true;
                if (word != css::AlignmentKeyword::Auto)
                    return false;
                css::AlignmentKeyword const from = parent_style ? (justify ? parent_style->justify_items_word.keyword : parent_style->align_items_word.keyword)
                                                                : css::AlignmentKeyword::Normal;
                return from == css::AlignmentKeyword::Normal || from == css::AlignmentKeyword::Auto;
            };
            bool const center_across = s.justify_self_word.keyword == css::AlignmentKeyword::AnchorCenter
                ? !has_left && !has_right : box.area_anchor_center_x && unsaid(true) && !s.margin_left.is_auto() && !s.margin_right.is_auto();
            bool const center_down = s.align_self_word.keyword == css::AlignmentKeyword::AnchorCenter
                ? !has_top && !has_bottom : box.area_anchor_center_y && unsaid(false) && !s.margin_top.is_auto() && !s.margin_bottom.is_auto();
            if (center_across) {
                if (std::optional<float> const center = placing.default_center(true)) {
                    x = *center - (margin_left + fragment.width + margin_right) / 2 + margin_left;
                    // Kept inside what the insets leave, where it fits there.
                    float const low = cb_x + (has_left ? left : 0.0f) + margin_left;
                    float const high = cb_x + cb_width - (has_right ? right : 0.0f) - margin_right - fragment.width;
                    if (high >= low)
                        x = std::clamp(x, low, high);
                }
            }
            if (center_down) {
                if (std::optional<float> const center = placing.default_center(false)) {
                    y = *center - (margin_top + fragment.height + margin_bottom) / 2 + margin_top;
                    float const low = cb_y + (has_top ? top : 0.0f) + margin_top;
                    float const high = cb_y + cb_height - (has_bottom ? bottom : 0.0f) - margin_bottom - fragment.height;
                    if (high >= low)
                        y = std::clamp(y, low, high);
                }
            }
            shift_fragment(fragment, x - fragment.x, y - fragment.y);
            fragment.positioned = true;
            fragment.out_of_flow = true;
            fragment.fixed = viewport && s.position == css::Position::Fixed;
            fragment.z_index = s.z_index.value_or(0);
            fragment.stacking_context = s.z_index.has_value() || s.effects_stack() || s.position == css::Position::Fixed;
            if (in_top_layer(*box.element)) {
                // Over everything the page stacks, z-index or not.
                fragment.z_index = std::numeric_limits<int>::max();
                fragment.stacking_context = true;
            }
            if (s.transformed())
                apply_transform(fragment, s, cb_width);
            // Whether its margin box goes past the room the insets leave in
            // the containing block (§4.2's inset-modified containing block).
            PlacedOutOfFlow placed;
            float const room_left = cb_x + (has_left ? left : 0.0f);
            float const room_right = cb_x + cb_width - (has_right ? right : 0.0f);
            float const room_top = cb_y + (has_top ? top : 0.0f);
            float const room_bottom = cb_y + cb_height - (has_bottom ? bottom : 0.0f);
            placed.room_width = room_right - room_left;
            placed.room_height = room_bottom - room_top;
            float const box_left = x - margin_left;
            float const box_top = y - margin_top;
            float const slack = 0.5f;
            // The box where its anchor's scrolling has it, against the room
            // moved the same where an edge of it is the anchor's.
            float const at_left = box_left + followed_x;
            float const at_top = box_top + followed_y;
            placed.overflows = at_left < room_left + (left_moves ? followed_x : 0.0f) - slack
                || at_left + margin_left + fragment.width + margin_right > room_right + (right_moves ? followed_x : 0.0f) + slack
                || at_top < room_top + (top_moves ? followed_y : 0.0f) - slack
                || at_top + margin_top + fragment.height + margin_bottom > room_bottom + (bottom_moves ? followed_y : 0.0f) + slack;
            // The tree is made with nothing scrolled: the box goes back by
            // the offset it was laid out at, and follows from there.
            if (remembered_x != 0 || remembered_y != 0)
                shift_fragment(fragment, -remembered_x, -remembered_y);
            fragment.anchor_follow = std::move(follow);
            placed.scrolled_x = scrolled_now.x;
            placed.scrolled_y = scrolled_now.y;
            placed.fragment = std::move(fragment);
            return placed;
        }
    }


    // A rectangle in page coordinates, for the sticky pass below.
    struct Edges {
        float left = 0;
        float top = 0;
        float right = 0;
        float bottom = 0;
        float width() const { return right - left; }
        float height() const { return bottom - top; }
    };

    // All that a box that scrolls can show: its padding box, out to the
    // margin edges of what is in flow in it where the flow put that — before
    // a relative offset or a translation moved it — and the padding after.
    static Edges scrollable_block(Box const& parent, float outer_x, float outer_y, float outer_width, float outer_height, bool cb_rtl)
    {
        Edges all { outer_x, outer_y, outer_x + outer_width, outer_y + outer_height };
        ComputedStyle const& style = *parent.style;
        float const pad_left = resolve(style.padding_left, outer_width);
        float const pad_right = resolve(style.padding_right, outer_width);
        float const pad_top = resolve(style.padding_top, outer_width);
        float const pad_bottom = resolve(style.padding_bottom, outer_width);
        float const content_width = std::max(0.0f, outer_width - pad_left - pad_right);
        for (Box const& child : parent.children) {
            if (child.out_of_flow || child.fixed)
                continue;
            float x = child.x;
            float y = child.y;
            float margin_left = 0;
            float margin_right = 0;
            float margin_top = 0;
            float margin_bottom = 0;
            if (ComputedStyle const* const s = child.style) {
                if (s->position == css::Position::Relative) {
                    x -= relative_dx(*s, content_width, cb_rtl);
                    y -= relative_dy(*s, std::max(0.0f, outer_height - pad_top - pad_bottom));
                }
                if (s->transformed() && !child.transform) {
                    css::Matrix4 const matrix = transform_matrix(child, *s, content_width);
                    if (matrix.is_translation_2d()) {
                        x -= static_cast<float>(matrix.m[3][0]);
                        y -= static_cast<float>(matrix.m[3][1]);
                    }
                }
                margin_left = resolve(s->margin_left, content_width);
                margin_right = resolve(s->margin_right, content_width);
                margin_top = resolve(s->margin_top, content_width);
                margin_bottom = resolve(s->margin_bottom, content_width);
            }
            all.left = std::min(all.left, x - margin_left - pad_left);
            all.top = std::min(all.top, y - margin_top - pad_top);
            all.right = std::max(all.right, x + child.width + margin_right + pad_right);
            all.bottom = std::max(all.bottom, y + child.height + margin_bottom + pad_bottom);
        }
        return all;
    }

    // css-position-3 §6.3: a box that sticks stays inside what its offsets
    // leave of the scrollport it is in, and never leaves the block that
    // contains it. A box whose offset holds it clear of an edge it already
    // sits past is moved to meet that edge, as far as its containing block
    // allows and no further. An offset that is already satisfied moves
    // nothing, which is why zero stays inside every clamp.
    //
    // The offsets are measured from where the flow put the box, not from
    // where it stands: the box records how far it has been stuck, so that
    // when the scrollport moves — the reader scrolls the page or the box
    // around it — it can be stuck again from the same flow position, and
    // comes back to it when the scrollport does.
    static void stick(Fragment& box, Edges const& cb, Edges const& port)
    {
        ComputedStyle const& s = *box.style;
        float const cb_width = cb.width();
        float const margin_left = resolve(s.margin_left, cb_width);
        float const margin_right = resolve(s.margin_right, cb_width);
        float const margin_top = resolve(s.margin_top, cb_width);
        float const margin_bottom = resolve(s.margin_bottom, cb_width);
        float const flow_x = box.x - box.sticky_dx;
        float const flow_y = box.y - box.sticky_dy;
        // A sticky offset is measured from the scrollport's edge, and a
        // percentage of it is of the scrollport's own size.
        float dx = 0;
        if (!s.left.is_auto()) {
            float const limit = port.left + resolve(s.left, port.width());
            if (flow_x < limit)
                dx = limit - flow_x;
        }
        if (!s.right.is_auto()) {
            float const limit = port.right - resolve(s.right, port.width());
            if (flow_x + box.width + dx > limit)
                dx -= flow_x + box.width + dx - limit;
        }
        dx = std::clamp(dx, std::min(0.0f, cb.left + margin_left - flow_x),
            std::max(0.0f, cb.right - margin_right - flow_x - box.width));
        float dy = 0;
        if (!s.top.is_auto()) {
            float const limit = port.top + resolve(s.top, port.height());
            if (flow_y < limit)
                dy = limit - flow_y;
        }
        if (!s.bottom.is_auto()) {
            float const limit = port.bottom - resolve(s.bottom, port.height());
            if (flow_y + box.height + dy > limit)
                dy -= flow_y + box.height + dy - limit;
        }
        dy = std::clamp(dy, std::min(0.0f, cb.top + margin_top - flow_y),
            std::max(0.0f, cb.bottom - margin_bottom - flow_y - box.height));
        if (dx != box.sticky_dx || dy != box.sticky_dy)
            shift_fragment(box, dx - box.sticky_dx, dy - box.sticky_dy);
        box.sticky_dx = dx;
        box.sticky_dy = dy;
    }

    // Walks the finished tree carrying two rectangles: the content box of
    // the block a child is in, and the scrollport around it — the padding
    // box of the nearest box that scrolls (css-position-3 §3.4), the viewport
    // where there is none. A box is settled before its own boxes are, so what is
    // inside it travels with it. Run again after a scrollport has moved,
    // it sticks every box afresh from its flow position; `scrolled` is
    // then how far each box that scrolls has had its content moved
    // (`apply_scroll`), null on the page as laid out, where nothing has.
    static void settle_sticky(Fragment& box, Edges const& cb, Edges port, ScrollOffsets const* scrolled)
    {
        if (box.style && box.style->position == css::Position::Sticky)
            stick(box, cb, port);
        Edges inner { box.x, box.y, box.x + box.width, box.y + box.height };
        if (box.style) {
            ComputedStyle const& s = *box.style;
            inner.left += s.border_left.width;
            inner.top += s.border_top.width;
            inner.right -= s.border_right.width;
            inner.bottom -= s.border_bottom.width;
            // A box that only clips (`overflow: clip`) is no scrollport: what
            // sticks inside it sticks to the one around it.
            if (css::scrolls(s.overflow_x) || css::scrolls(s.overflow_y))
                port = inner;
            float const width = cb.width();
            inner.left += resolve(s.padding_left, width);
            inner.top += resolve(s.padding_top, width);
            inner.right -= resolve(s.padding_right, width);
            inner.bottom -= resolve(s.padding_bottom, width);
            // What a box that scrolls contains is laid out over the whole
            // of what it can reach, not the part in its scrollport, and
            // has been moved up by however far it is scrolled: a heading
            // stuck inside a pane stays stuck the length of the pane's
            // content, which is what every engine shows.
            if (is_scroll_container(box)) {
                ScrollOffset const at = scrolled && box.element ? scroll_of(box, scrolled) : ScrollOffset {};
                inner.left -= at.x;
                inner.top -= at.y;
                inner.right += box.scroll_range_x - at.x;
                inner.bottom += box.scroll_range_y - at.y;
            }
        }
        // A table's rows and row groups are not what its parts stick
        // inside: a cell, a row or a row group that sticks moves within the
        // table — a heading row kept in view down a long table. Nor is a
        // box of the flow's own making: what is in it sticks inside the
        // block it was made for.
        bool passes_on = !box.style;
        if (box.style) {
            switch (box.style->display) {
            case css::Display::TableRowGroup:
            case css::Display::TableHeaderGroup:
            case css::Display::TableFooterGroup:
            case css::Display::TableRow:
                passes_on = true;
                break;
            default:
                break;
            }
        }
        for (Fragment& child : box.children)
            settle_sticky(child, passes_on ? cb : inner, port, scrolled);
        for (Fragment& child : box.skipped)
            settle_sticky(child, passes_on ? cb : inner, port, scrolled);
    }

    // How far a subtree reaches on the page: the far corner of the
    // rectangle everything in it needs, in page coordinates.
    struct Reach {
        float right = 0;
        float bottom = 0;
        void take(Reach const& other)
        {
            right = std::max(right, other.right);
            bottom = std::max(bottom, other.bottom);
        }
    };

    // Where a run of text ends on the page. A run written down the page
    // carries the page's y in `x` and the page's x in `baseline_y`, and it
    // takes `width` along its own inline axis whichever way it reads, so
    // its far corner is the same either way. Across the baseline the face
    // says how far the glyphs reach — a turned run's ascenders face one
    // way in `vertical-rl` and the other in `sideways-lr`, so the further
    // of the two answers for both.
    static Reach run_reach(TextRun const& run)
    {
        if (!run.style || !run.fonts)
            return {};
        text::FaceMetrics const face = run.fonts->primary().metrics(run.style->font_size);
        if (css::is_vertical(run.mode))
            return Reach { run.baseline_y + std::max(face.ascent, face.descent), run.x + run.width };
        return Reach { run.x + run.width, run.baseline_y + face.descent };
    }

    // css-overflow-3 §3: what a box that scrolls can be moved to reveal.
    // The scrollable overflow region is the union of the box's own padding
    // box with everything inside it, and only its end edges matter — a
    // reader cannot scroll back past the point the content starts at, so
    // anything reaching off the start edge stays out of reach here, as it
    // does in every engine. The end padding is part of the region.
    //
    // The walk stops at a box that scrolls: that box holds its own content
    // and clips it, so what is inside it is not the reach of the box
    // around it, only its own border box is. A fixed box does not move
    // with the content and so adds nothing to what scrolling can reveal.
    // Returns this subtree's reach, having settled every scroll container
    // within it. `cb_width` is the width the box's own percentages were
    // resolved against, which is what its padding is a percentage of.
    Reach settle_scroll(Fragment& box, float cb_width) const
    {
        Reach const flat = settle_scroll_flat(box, cb_width);
        // A box drawn through a transform reaches as far as the transform
        // takes what it holds (css-overflow-3 §2.2).
        bool const turned = box.style && box.style->transforms
            && (box.style->transforms->frame & css::Transforms::frame_turned) != 0;
        if (!box.transform || turned)
            return flat;
        double left = 0;
        double top = 0;
        double right = 0;
        double bottom = 0;
        if (!box.transform->about(static_cast<double>(box.x), static_cast<double>(box.y))
                 .map_rect(static_cast<double>(box.x), static_cast<double>(box.y), static_cast<double>(flat.right - box.x),
                     static_cast<double>(flat.bottom - box.y), left, top, right, bottom))
            return Reach {};
        return Reach { static_cast<float>(right), static_cast<float>(bottom) };
    }
    Reach settle_scroll_flat(Fragment& box, float cb_width) const
    {
        Reach const own { box.x + box.width, box.y + box.height };
        // What is inside the box, kept apart from the box's own border box:
        // the box itself is the scrollport, not something to scroll to.
        Reach inside {};
        float inner_width = box.width;
        if (box.style) {
            ComputedStyle const& s = *box.style;
            inner_width = std::max(0.0f,
                box.width - s.border_left.width - s.border_right.width
                    - resolve(s.padding_left, cb_width) - resolve(s.padding_right, cb_width));
        }
        // And the margin boxes of what is in flow inside it, which the end
        // padding comes after (css-overflow-3 §2.2): a child pulled up by a
        // negative margin ends its margin box before its border box, and the
        // padding counts from there.
        Reach in_flow {};
        // Skipped contents settle their own scrollers for a script that
        // measures them, and reach nothing: paint containment holds them.
        for (Fragment& child : box.skipped)
            static_cast<void>(settle_scroll(child, inner_width));
        for (Fragment& child : box.children) {
            Reach const child_reach = settle_scroll(child, inner_width);
            if (child.fixed)
                continue;
            inside.take(child_reach);
            if (child.style && (child.style->position == css::Position::Absolute))
                continue;
            float const margin_right = child.style ? resolve(child.style->margin_right, inner_width) : 0.0f;
            float const margin_bottom = child.style ? resolve(child.style->margin_bottom, inner_width) : 0.0f;
            in_flow.take(Reach { child.x + child.width + margin_right, child.y + child.height + margin_bottom });
        }
        for (TextRun const& run : box.runs) {
            inside.take(run_reach(run));
            in_flow.take(run_reach(run));
        }
        Reach subtree = own;
        subtree.take(inside);
        if (!box.style || !box.style->overflow_applies)
            return subtree;
        ComputedStyle const& s = *box.style;
        if (!css::scrolls(s.overflow_x) && !css::scrolls(s.overflow_y)) {
            // What `overflow: clip` cuts away is not there to be scrolled to.
            if (s.overflow_x == css::Overflow::Clip)
                subtree.right = own.right;
            if (s.overflow_y == css::Overflow::Clip)
                subtree.bottom = own.bottom;
            return subtree;
        }
        // The region is the scrollport itself joined with what is inside
        // it, and the scroll container's end padding comes after that
        // content — a list scrolled to its end shows the padding below the
        // last item, as it does in every engine.
        float const port_right = box.x + box.width - s.border_right.width;
        float const port_bottom = box.y + box.height - s.border_bottom.width;
        if (css::scrolls(s.overflow_x)) {
            box.scroll_range_x = std::max(
                0.0f, std::max(inside.right, in_flow.right + resolve(s.padding_right, cb_width)) - port_right);
        }
        if (css::scrolls(s.overflow_y)) {
            box.scroll_range_y = std::max(
                0.0f, std::max(inside.bottom, in_flow.bottom + resolve(s.padding_bottom, cb_width)) - port_bottom);
        }
        return own;
    }
    PageImage image_for(dom::Element const& element) const
    {
        if (!images)
            return {};
        auto const it = images->find(&element);
        if (it == images->end())
            return {};
        PageImage image = it->second;
        // image-orientation: none (css-images-3 §6.2): the picture as it was
        // stored, the turn its Exif block asked for taken back.
        ComputedStyle const* const style = image.bitmap ? style_of(element) : nullptr;
        if (style && style->image_orientation_none && image.bitmap->natural.orientation > 1 && !image.cross_origin)
            image.bitmap = as_stored(image.bitmap);
        // image-resolution (css-images-4 §5.1): so many of a raster
        // picture's pixels to the CSS px, beside what its source says.
        if (style && !style->image_resolution.usual() && !image.bitmap->natural.vector && element.is_html("img"))
            image.density *= style->image_resolution.of(image.bitmap->natural.resolution, device_scale);
        return image;
    }

    // Whether an element is laid out as a replaced box, as HTML's rendering
    // section expects (§15.4.1): an object is one only while it shows an
    // image or a document — one showing its fallback content is an ordinary
    // element, its children laid out — and one not decided yet is kept as the
    // box it will most likely be. Laid out without a realm nothing is decided,
    // and every object is replaced.
    bool shows_replaced(dom::Element const& element) const
    {
        if (!is_replaced(element))
            return false;
        if (!embedded || !element.is_html("object"))
            return true;
        auto const it = embedded->find(&element);
        return it == embedded->end() || it->second != Embedded::Fallback;
    }

    // An embed that represents nothing is still a replaced box, but one with
    // no size of its own, so it takes none unless one is written for it
    // (embed-change-src-2.html expects 0). An embed not decided yet represents
    // nothing so far.
    bool represents_nothing(dom::Element const& element) const
    {
        if (!embedded || !element.is_html("embed"))
            return false;
        auto const it = embedded->find(&element);
        return it == embedded->end() || it->second == Embedded::Nothing;
    }

    // The picture a replaced box shows: the one fetched for it — or, for
    // an <svg>, its content drawn at the box's size, once per size, since
    // the intrinsic passes lay a box out more than once before the flow
    // places it.
    struct SvgPicture {
        int width;
        int height;
        std::shared_ptr<Bitmap const> bitmap;
    };
    mutable std::unordered_map<dom::Element const*, SvgPicture> svg_pictures;
    // Line clamps (css-overflow-4 §6), innermost last: a box that clamps
    // counts the lines of its block formatting context as they are made,
    // and a box with a formatting context of its own inside it — an
    // inline-block, a float, a flex item — is a barrier its lines do not
    // pass. Each line box gets the next number, which its runs keep.
    struct LineClamp {
        bool barrier = false;
        int remaining = 0; // lines still to be kept
        std::uint32_t cut_line = 0; // the number of the last line kept
        float cut_bottom = 0; // that line's bottom as it was made
        // What text-box-trim takes off that line's end when it is the last
        // formatted line of a box that trims its end (css-inline-3 §6.2).
        float cut_end_room = 0;
        std::optional<float> cut_baseline; // and the first of its runs' baseline then
        bool more = false; // a line came after it
    };
    mutable std::vector<LineClamp> line_clamps;
    // The multi-column containers being laid out, innermost last: where a
    // spanner inside one stands across it (css-multicol-1 §6) and the
    // stretches of the flow the spanners took. `depth` is the formatting
    // context depth (line_clamps' size) of the container's own content: a
    // box with column-span: all is a spanner only there, not inside a
    // formatting context of its own.
    struct SpanScope {
        float x = 0;
        float width = 0;
        std::size_t depth = 0;
        struct Span {
            dom::Element const* element = nullptr;
            float top = 0;
            float bottom = 0;
        };
        std::vector<Span> spans;
        // Boxes standing open between the container and what is laid out
        // that hold fixed-position boxes (a transform, a filter, paint
        // containment): none of their descendants spans (§6.1).
        std::size_t blocked = 0;
        // How tall a column may be, where that is known before the content
        // is cut: a box taller than it will be broken apart.
        float column_limit = std::numeric_limits<float>::infinity();
    };
    mutable std::uint32_t next_line = 0;
    // Which of the boxes of `absolute_stack` hold the fixed boxes inside
    // them as well (a transformed box, one with a filter, with
    // containment): one entry for each list there. Declared last: the
    // layouter is initialised as an aggregate.
    mutable std::vector<char> absolute_holds_fixed;
    std::shared_ptr<Bitmap const> picture_for(dom::Element const& element,
        std::shared_ptr<Bitmap const> bitmap, float width, float height) const
    {
        if (!element.is_svg("svg")) {
            // A vector picture stretched over its box (object-fit's fill)
            // is drawn again at the box's size, so it is as sharp there as
            // a browser draws it, not a smaller picture scaled up.
            ComputedStyle const* const style = style_of(element);
            if (bitmap && bitmap->natural.vector && style && style->object_fit == css::ObjectFit::Fill
                && std::isfinite(width) && std::isfinite(height)) {
                int const w = static_cast<int>(std::lround(width));
                int const h = static_cast<int>(std::lround(height));
                if ((w != bitmap->width() || h != bitmap->height()) && w > 0 && h > 0) {
                    if (std::shared_ptr<Bitmap const> drawn = bitmap->natural.vector->at(w, h))
                        return drawn;
                }
            }
            return bitmap;
        }
        if (!std::isfinite(width) || !std::isfinite(height))
            return nullptr;
        int const w = static_cast<int>(std::lround(width));
        int const h = static_cast<int>(std::lround(height));
        if (w <= 0 || h <= 0 || static_cast<long long>(w) * h > 32'000'000)
            return nullptr;
        if (auto const it = svg_pictures.find(&element);
            it != svg_pictures.end() && it->second.width == w && it->second.height == h)
            return it->second.bitmap;
        // The pictures its <image> elements name are the page's, fetched
        // with the rest: drawn once they are in.
        svg::Pictures const fetched = [this](dom::Element const& image) -> std::shared_ptr<Bitmap const> {
            if (!images)
                return nullptr;
            // (image_for: as stored where image-orientation says none.)
            return image_for(image).bitmap;
        };
        auto picture = std::make_shared<Bitmap const>(
            svg::render(element, styles, static_cast<float>(w), static_cast<float>(h), &fetched));
        svg_pictures[&element] = SvgPicture { w, h, picture };
        return picture;
    }

    // A media element's controls over its content box, when it has the
    // controls attribute: the shell's view of it, or the look of one that
    // has not been played (paused at the start) until the shell has one.
    void attach_media_controls(Box& fragment, dom::Element const& element, ComputedStyle const& style,
        float x, float y, float width, float height) const
    {
        bool const video = element.is_html("video");
        if ((!video && !element.is_html("audio")) || !element.has_attribute("controls"))
            return;
        // Its replaced content skipped (css-contain-2 §4.1): no controls either.
        if (style.content_visibility == ComputedStyle::ContentVisibility::Hidden)
            return;
        static auto const untouched = std::make_shared<MediaControlsView const>();
        std::shared_ptr<MediaControlsView const> view = untouched;
        if (controls) {
            if (auto const found = controls->media.find(&element); found != controls->media.end() && found->second)
                view = found->second;
        }
        fragment.media_controls = Fragment::MediaControlsBox { x, y, width, height, video, device_scale, std::move(view), &fonts_for(style) };
    }

    // A picture in its content box (css-images-3 §5.5): stretched over it
    // unless object-fit says to keep its shape — whole inside the box,
    // covering it, at its own size, or the smaller of the first and the
    // last — and then object-position says where in the box it stands, a
    // percentage lining that point of the picture up with the same point of
    // the box. A picture with no size of its own, or none on one side, takes
    // the box's there (§5.2, the default sizing algorithm), and a vector
    // picture is drawn again at the size it is given. Not an <svg> in the
    // page, which is drawn at its box's size, nor a frame, whose box is its
    // document's.
    Fragment::ImageBox fitted_picture(dom::Element const& element, ComputedStyle const& style,
        std::shared_ptr<Bitmap const> bitmap, float density, float x, float y, float width, float height) const
    {
        // Its replaced content skipped (css-contain-2 §4.1): the box keeps
        // its place, nothing is painted in it.
        if (style.content_visibility == ComputedStyle::ContentVisibility::Hidden)
            bitmap.reset();
        Fragment::ImageBox box { std::move(bitmap), x, y, width, height, std::nullopt };
        box.video = element.is_html("video");
        if (box.video && images) {
            // (Its poster is a still picture, not a frame.)
            if (auto const held = images->find(&element); held != images->end() && held->second.poster)
                box.video = false;
        }
        box.crisp = style.image_rendering == css::ImageRendering::CrispEdges || style.image_rendering == css::ImageRendering::Pixelated;
        bool const scripted = element.is_html("canvas"); // a picture in CSS px, whatever the screen
        bool const fitted = scripted || element.is_html("video") || element.is_html("img") || element.is_html("embed") || element.is_html("object")
            || element.is_html("input");
        if (!box.bitmap || !fitted || width <= 0 || height <= 0)
            return box;
        // A picture is fitted across and down the page: in a vertical frame,
        // laid out turned, the box's width there is its height on the page.
        bool const turned = css::is_vertical(frame_mode);
        float const wide = turned ? height : width;
        float const tall = turned ? width : height;
        Bitmap::NaturalSize const& own = box.bitmap->natural;
        float const per_pixel = scripted ? device_scale : density > 0 ? 1.0f / density : 1.0f;
        float const picture_width = static_cast<float>(box.bitmap->width()) * per_pixel;
        float const picture_height = static_cast<float>(box.bitmap->height()) * per_pixel;
        if (picture_width <= 0 || picture_height <= 0)
            return box;
        // The part of the picture that is its content: all of it, or what
        // object-view-box frames, which then has a size and a ratio whatever
        // the picture has.
        // (A picture with no size of its own has nothing for it to frame.)
        std::optional<ViewRect> const view = style.object_view_box && own.width && own.height
            ? view_rect(*style.object_view_box, picture_width, picture_height)
            : std::nullopt;
        if (!view && style.object_fit == css::ObjectFit::Fill && style.object_position_x.kind == LengthPercent::Kind::Percent
            && style.object_position_y.kind == LengthPercent::Kind::Percent)
            return box; // stretched over the box, wherever it is put
        float const natural_width = view ? view->width : picture_width;
        float const natural_height = view ? view->height : picture_height;
        bool const has_width = view || own.width;
        bool const has_height = view || own.height;
        bool const has_ratio = view || own.ratio;
        struct Size {
            float width;
            float height;
        };
        Size const whole { wide, tall };
        // The largest size of the picture's ratio inside the box, or the
        // smallest that covers it; the box itself for one with no ratio.
        auto const constrained = [&](bool covering) {
            if (!has_ratio)
                return whole;
            float const across = wide / natural_width;
            float const down = tall / natural_height;
            float const by = covering ? std::max(across, down) : std::min(across, down);
            return Size { natural_width * by, natural_height * by };
        };
        auto const unscaled = [&] {
            if (has_width && has_height)
                return Size { natural_width, natural_height };
            if (has_width)
                return Size { natural_width, tall };
            if (has_height)
                return Size { wide, natural_height };
            return constrained(false);
        };
        // The smaller of two sizes of one shape.
        auto const lesser = [](Size const& a, Size const& b) { return a.width <= b.width && a.height <= b.height ? a : b; };
        Size size = whole;
        switch (style.object_fit) {
        case css::ObjectFit::Contain: size = constrained(false); break;
        case css::ObjectFit::Cover: size = constrained(true); break;
        case css::ObjectFit::None: size = unscaled(); break;
        case css::ObjectFit::ScaleDown: size = lesser(unscaled(), constrained(false)); break;
        case css::ObjectFit::CoverScaleDown: size = lesser(unscaled(), constrained(true)); break;
        case css::ObjectFit::Fill: break;
        }
        // Where it stands, from the box's corner on the page.
        Fragment::ImageBox::Drawn drawn;
        drawn.width = size.width;
        drawn.height = size.height;
        drawn.x = resolve(style.object_position_x, wide - drawn.width);
        drawn.y = resolve(style.object_position_y, tall - drawn.height);
        if (view) {
            // The whole picture, at the scale that puts the framed part there.
            float const across = size.width / view->width;
            float const down = size.height / view->height;
            drawn.x -= view->x * across;
            drawn.y -= view->y * down;
            drawn.width = picture_width * across;
            drawn.height = picture_height * down;
        }
        if (own.vector && std::isfinite(drawn.width) && std::isfinite(drawn.height)) {
            int const w = static_cast<int>(std::lround(drawn.width));
            int const h = static_cast<int>(std::lround(drawn.height));
            if (w > 0 && h > 0 && static_cast<long long>(w) * h <= 32'000'000 && (w != box.bitmap->width() || h != box.bitmap->height())) {
                if (std::shared_ptr<Bitmap const> again = own.vector->at(w, h))
                    box.bitmap = std::move(again);
            }
        }
        if (turned) {
            // Into the frame's own axes, as its boxes are kept until the
            // frame is turned onto the page: across the page is the block
            // axis (stacking leftward in the -rl modes), down it the inline
            // axis (running upward in sideways-lr).
            bool const leftward = frame_mode == css::WritingMode::VerticalRl || frame_mode == css::WritingMode::SidewaysRl;
            bool const upward = frame_mode == css::WritingMode::SidewaysLr;
            Fragment::ImageBox::Drawn const on_page = drawn;
            drawn.width = on_page.height;
            drawn.height = on_page.width;
            drawn.x = upward ? width - on_page.height - on_page.y : on_page.y;
            drawn.y = leftward ? height - on_page.width - on_page.x : on_page.x;
        }
        drawn.x += x;
        drawn.y += y;
        box.drawn = drawn;
        return box;
    }

    // An <img> becomes an image item when a picture or a size is known;
    // otherwise its alt text stands in. The other replaced elements always
    // have a size (their own, or 300 by 150).
    void append_image(dom::Element const& element, ComputedStyle const* style,
        std::vector<InlineItem>& items) const
    {
        PageImage image = image_for(element);
        bool const sized = !style->width.is_auto() || !style->height.is_auto()
            || attribute_length(element, "width") || attribute_length(element, "height")
            || !element.is_html("img");
        if (image.bitmap || sized) {
            InlineItem item(InlineItem::Kind::Image, {}, style, &element);
            item.image = std::move(image.bitmap);
            item.image_density = image.density;
            items.push_back(std::move(item));
            return;
        }
        if (dom::Attr const* alt = element.find_attribute("alt"); alt && !alt->value.empty())
            append_text(decode_utf8("[" + alt->value + "]"), style, items, &element);
    }

    text::FontStack const& fonts_for(ComputedStyle const& style) const
    {
        if (auto const it = fonts.find(&style); it != fonts.end())
            return *it->second;
        text::FontRequest request;
        if (style.font_family)
            request.families = *style.font_family;
        request.weight = style.font_weight;
        request.stretch = style.font_stretch;
        request.italic = style.slanted();
        text::FontStack const& stack = text::FontManager::instance().resolve(request);
        fonts.emplace(&style, &stack);
        return stack;
    }

    // The width of text set in a style, shaped as a paragraph of its own
    // (its bidi levels resolved from it): for text whose direction the
    // caller does not know, a control's value, a marker.
    float measure(ComputedStyle const& style, std::u32string_view text) const
    {
        ++t_census.measures;
        CensusTimer const timed(&t_census.measures_ms);
        text::FontStack const& stack = fonts_for(style);
        if (stack.builtin_alone())
            return stack.measure(text, style.font_size) + extra_spacing(style, text);
        return stack.shape(text, shaping_for(style, false, true))->width;
    }

    // A piece of a line of one bidi level, shaped as it is drawn, with the
    // characters around it in its paragraph as context (ShapedText.h).
    std::shared_ptr<text::ShapedText const> shaped_word(ComputedStyle const& style, std::u32string_view text,
        std::uint8_t level, std::u32string_view before = {}, std::u32string_view after = {}) const
    {
        return fonts_for(style).shape(text, shaping_for(style, (level & 1) != 0), before, after);
    }

    // What letter-spacing and word-spacing add to a run in the built-in
    // face: one letter's worth after every character, including the last,
    // and one word's worth after every word separator (css-text-3 §8.1).
    // Shaping (ShapedText.cpp) steps the same amounts, so a run's measured
    // width and its drawn width stay the same number.
    static float extra_spacing(ComputedStyle const& style, std::u32string_view text)
    {
        if (style.letter_spacing == 0 && style.word_spacing == 0)
            return 0;
        float extra = style.letter_spacing * static_cast<float>(text.size());
        if (style.word_spacing != 0) {
            for (char32_t const c : text) {
                if (text::is_word_separator(c))
                    extra += style.word_spacing;
            }
        }
        return extra;
    }

    // What a closed details shows is its first summary alone (HTML §15.3.11):
    // every other child — elements and text — makes no box until it opens.
    // Their styles are computed all the same, as in every engine.
    bool hidden_by_details(dom::Node const& node) const
    {
        dom::Node const* const parent = node.parent();
        if (!parent || !parent->is_element() || parent == details_shown)
            return false;
        auto const& details = static_cast<dom::Element const&>(*parent);
        if (!details.is_html("details") || details.has_attribute("open"))
            return false;
        if (!node.is_element() || !static_cast<dom::Element const&>(node).is_html("summary"))
            return true;
        for (dom::Node const* child : details.children()) {
            if (child->is_element() && static_cast<dom::Element const*>(child)->is_html("summary"))
                return child != &node;
        }
        return true;
    }

    // What a closed details hides is laid out all the same (HTML §15.3.11:
    // its ::details-content slot is display: block with content-visibility:
    // hidden, so size-contained, zero tall): below the summary, at the
    // details' width, set aside where only measuring finds it — the boxes
    // scripts ask about, never painted or hit. Its out-of-flow boxes stay
    // inside with it, as that containment makes the slot their containing
    // block, fixed ones too.
    void lay_out_closed_details(dom::Element const& details, ComputedStyle const& style, float x, float y,
        float width, Box& fragment, int list_depth) const
    {
        std::vector<dom::Node const*> hidden;
        for (dom::Node const* child : dom::flat_children(details)) {
            if (hidden_by_details(*child))
                hidden.push_back(child);
        }
        if (hidden.empty())
            return;
        dom::Element const* const outer = details_shown;
        details_shown = &details;
        absolute_stack.emplace_back();
        absolute_holds_fixed.push_back(1);
        Box content;
        content.x = x;
        content.y = y;
        content.width = width;
        FloatContext floats;
        content.height = layout_children(details, style, x, y, width, content, list_depth, floats, false, false,
            std::nullopt, &hidden, true);
        std::vector<OutOfFlow> const boxes = std::move(absolute_stack.back());
        absolute_stack.pop_back();
        absolute_holds_fixed.pop_back();
        place_out_of_flow(boxes, x, y, width, 0, content, list_depth, style.direction == css::Direction::Rtl);
        details_shown = outer;
        fragment.skipped.push_back(std::move(content));
    }

    ComputedStyle const* style_of(dom::Element const& element) const
    {
        if (hidden_by_details(element))
            return nullptr;
        auto const it = styles.find(&element);
        return it == styles.end() ? nullptr : &turned(it->second);
    }

    // The nodes that make `element`'s boxes, in order: its children, with
    // a display: contents child replaced by its own children in turn. The
    // walks that only ask what kind of boxes there are read this; the ones
    // that make boxes meet the contents element itself, to give its text
    // its style and to make its ::before and ::after.
    void append_box_children(dom::Element const& element, std::vector<dom::Node const*>& out) const
    {
        for (dom::Node const* child : dom::flat_children(element)) {
            if (child->is_element()) {
                auto const& child_element = static_cast<dom::Element const&>(*child);
                ComputedStyle const* const child_style = style_of(child_element);
                if (child_style && is_contents(*child_style)) {
                    append_box_children(child_element, out);
                    continue;
                }
            }
            out.push_back(child);
        }
    }

    std::vector<dom::Node const*> box_children(dom::Element const& element) const
    {
        std::vector<dom::Node const*> out;
        append_box_children(element, out);
        return out;
    }

    // The style a text node's run wears when it is laid out among nodes
    // `holder` styles: that one, unless the text came out of a display:
    // contents parent in a run of box children, whose style it inherits.
    ComputedStyle const* text_style(dom::Node const& text, ComputedStyle const* holder) const
    {
        // The parent it is drawn under: the slot it was assigned to, when
        // it was assigned to one.
        dom::Node const* const parent = dom::flat_parent(text);
        if (parent && parent->is_element()) {
            ComputedStyle const* const own = style_of(static_cast<dom::Element const&>(*parent));
            if (own && is_contents(*own))
                return own;
        }
        return holder;
    }

    // A display: contents element whose boxes are all table parts, blank
    // text aside: it stands in a run of table parts as they would, and the
    // anonymous table around the run takes its parts as its own.
    bool holds_only_table_parts(dom::Element const& element) const
    {
        ComputedStyle const* const style = style_of(element);
        if (!style || !is_contents(*style) || before_of(style) || after_of(style))
            return false;
        bool any = false;
        for (dom::Node const* child : dom::flat_children(element)) {
            if (hidden_by_details(*child))
                continue;
            if (child->is_text()) {
                if (!is_blank(static_cast<dom::Text const*>(child)->data))
                    return false;
                continue;
            }
            if (!child->is_element())
                continue;
            auto const& child_element = static_cast<dom::Element const&>(*child);
            ComputedStyle const* const child_style = style_of(child_element);
            if (!child_style || child_style->display == Display::None)
                continue;
            if (is_contents(*child_style)) {
                if (!holds_only_table_parts(child_element))
                    return false;
            } else if (!is_table_internal(child_style->display)) {
                return false;
            }
            any = true;
        }
        return any;
    }

    // Whether a child begins a run of table parts outside a table, which
    // an anonymous table then wraps (CSS 2.1 §17.2.1).
    bool starts_table_run(dom::Element const& element, ComputedStyle const& style) const
    {
        if (is_contents(style))
            return holds_only_table_parts(element);
        return is_table_internal(style.display) && !style.out_of_flow() && !is_floating(style);
    }

    // The element whose box holds `element`'s: its parent, or past a
    // display: contents one the nearest ancestor with a box. Nothing for
    // the root.
    dom::Element const* box_parent(dom::Element const& element) const
    {
        for (dom::Node const* up = dom::flat_parent(element); up && up->is_element(); up = dom::flat_parent(*up)) {
            auto const& ancestor = static_cast<dom::Element const&>(*up);
            ComputedStyle const* const style = style_of(ancestor);
            if (!style || !is_contents(*style))
                return &ancestor;
        }
        return nullptr;
    }

    // Everything below reads a box's inline axis as its x and its block
    // axis as its y, which is what a horizontal writing mode means. A
    // vertical one is laid out through styles whose physical edges have
    // been permuted into that frame — the inline-start edge answering to
    // `left`, the block-start edge to `top` — and its fragments are turned
    // back into page coordinates when the frame is done. The properties
    // already written in flow-relative terms (the flex and grid axes, the
    // gutters) and the line-relative ones (float, clear, text-align,
    // vertical-align) are in the frame already and are left alone.
    ComputedStyle const& turned(ComputedStyle const& style) const
    {
        if (frame_mode == css::WritingMode::HorizontalTb)
            return style;
        auto const key = std::make_pair(&style, frame_mode);
        if (auto const it = turned_styles.find(key); it != turned_styles.end())
            return *it->second;
        auto copy = std::make_shared<ComputedStyle>(style);
        turn_style(*copy, style, frame_mode);
        ComputedStyle const* const made = copy.get();
        turned_styles.emplace(key, copy);
        physical_styles.emplace(made, &style);
        owned_styles.push_back(std::move(copy));
        return *made;
    }

    // The physical style a turned one stands for: what the painter reads,
    // since it draws a `border-top` at the box's top edge whichever way the
    // content inside it runs.
    // Size containment on a box laid out in this frame, by axis.
    bool vertical_frame() const { return css::is_vertical(frame_mode); }
    std::optional<float> contained_width(ComputedStyle const& style, dom::Element const* element) const
    {
        return contained_size(style, element, true, vertical_frame());
    }
    std::optional<float> contained_height(ComputedStyle const& style, dom::Element const* element) const
    {
        return contained_size(style, element, false, vertical_frame());
    }

    ComputedStyle const* physical(ComputedStyle const* style) const
    {
        if (!style)
            return nullptr;
        auto const it = physical_styles.find(style);
        return it == physical_styles.end() ? style : it->second;
    }

    void turn_style(ComputedStyle& to, ComputedStyle const& from, css::WritingMode mode) const
    {
        bool const up = css::inline_runs_up(mode);
        bool const left = css::blocks_run_left(mode);
        auto const across = [&](auto const& top, auto const& bottom, bool at_start) {
            return at_start == !up ? top : bottom;
        };
        auto const along = [&](auto const& page_left, auto const& page_right, bool at_start) {
            return at_start == left ? page_right : page_left;
        };
        to.margin_left = across(from.margin_top, from.margin_bottom, true);
        to.margin_right = across(from.margin_top, from.margin_bottom, false);
        to.margin_top = along(from.margin_left, from.margin_right, true);
        to.margin_bottom = along(from.margin_left, from.margin_right, false);
        to.padding_left = across(from.padding_top, from.padding_bottom, true);
        to.padding_right = across(from.padding_top, from.padding_bottom, false);
        to.padding_top = along(from.padding_left, from.padding_right, true);
        to.padding_bottom = along(from.padding_left, from.padding_right, false);
        to.border_left = across(from.border_top, from.border_bottom, true);
        to.border_right = across(from.border_top, from.border_bottom, false);
        to.border_top = along(from.border_left, from.border_right, true);
        to.border_bottom = along(from.border_left, from.border_right, false);
        to.left = across(from.top, from.bottom, true);
        to.right = across(from.top, from.bottom, false);
        to.top = along(from.left, from.right, true);
        to.bottom = along(from.left, from.right, false);
        to.width = from.height;
        to.height = from.width;
        to.contain_intrinsic_width = from.contain_intrinsic_height;
        to.contain_intrinsic_height = from.contain_intrinsic_width;
        to.min_width = from.min_height;
        to.max_width = from.max_height;
        to.min_height = from.min_width;
        to.max_height = from.max_width;
        to.overflow_x = from.overflow_y;
        to.overflow_y = from.overflow_x;
        to.border_spacing_horizontal = from.border_spacing_vertical;
        to.border_spacing_vertical = from.border_spacing_horizontal;
        // A corner is named by the two edges that meet at it, so it moves
        // with them, and its two radii swap with the axes.
        auto const corner = [&](bool block_start, bool inline_start) {
            bool const page_top = inline_start == !up;
            bool const page_left = block_start != left;
            css::CornerRadius radius = page_top
                ? (page_left ? from.border_top_left_radius : from.border_top_right_radius)
                : (page_left ? from.border_bottom_left_radius : from.border_bottom_right_radius);
            std::swap(radius.x, radius.y);
            return radius;
        };
        to.border_top_left_radius = corner(true, true);
        to.border_top_right_radius = corner(true, false);
        to.border_bottom_right_radius = corner(false, false);
        to.border_bottom_left_radius = corner(false, true);
        // A transform is the page's own, whichever way the page is laid
        // out: the copy says how the frame it is applied in lies.
        if (from.transforms) {
            css::edit_transforms(to, [&](css::Transforms& t) {
                t.frame = static_cast<std::uint8_t>(css::Transforms::frame_turned | (up ? css::Transforms::frame_up : 0)
                    | (left ? css::Transforms::frame_left : 0));
            });
        }
        if (from.first_letter) {
            auto letter = std::make_shared<ComputedStyle>(*from.first_letter);
            turn_style(*letter, *from.first_letter, mode);
            to.first_letter = letter;
        }
        if (from.first_line) {
            auto line = std::make_shared<ComputedStyle>(*from.first_line);
            turn_style(*line, *from.first_line, mode);
            to.first_line = line;
        }
        if (from.generated) {
            // The painter reads a generated box's physical style as it does
            // an element's: each turned one is told which it stands for.
            auto made = std::make_shared<css::GeneratedContent>(*from.generated);
            if (made->before) {
                turn_style(made->before->style, from.generated->before->style, mode);
                physical_styles.emplace(&made->before->style, physical(&from.generated->before->style));
            }
            if (made->after) {
                turn_style(made->after->style, from.generated->after->style, mode);
                physical_styles.emplace(&made->after->style, physical(&from.generated->after->style));
            }
            to.generated = std::move(made);
        }
    }

    // A style turned into a named frame rather than the current one: what
    // a finished frame's fragments are restyled with on their way out into
    // the frame around them.
    ComputedStyle const* style_in(css::WritingMode mode, ComputedStyle const* style) const
    {
        if (!style)
            return nullptr;
        css::WritingMode const saved = frame_mode;
        frame_mode = mode;
        ComputedStyle const* const in = &turned(*physical(style));
        frame_mode = saved;
        return in;
    }

    // Which way a mode's two axes point on the page, as unit steps: the
    // inline axis is where the text advances, the block axis where the
    // lines stack. Two modes at right angles to each other are turned into
    // one another by reading each axis off in the other's terms.
    struct Axes {
        int inline_x = 1;
        int inline_y = 0;
        int block_x = 0;
        int block_y = 1;
    };

    static Axes axes_of(css::WritingMode mode)
    {
        switch (mode) {
        case css::WritingMode::HorizontalTb: return Axes { 1, 0, 0, 1 };
        case css::WritingMode::VerticalRl:
        case css::WritingMode::SidewaysRl: return Axes { 0, 1, -1, 0 };
        case css::WritingMode::VerticalLr: return Axes { 0, 1, 1, 0 };
        case css::WritingMode::SidewaysLr: return Axes { 0, -1, 1, 0 };
        }
        return Axes {};
    }

    // Whether a line's over side — the one its ascenders point at — is the
    // block-start edge. It is in every mode but `vertical-lr`, whose text
    // is turned the same way `vertical-rl`'s is while its lines stack the
    // other way, so its ascenders face the block END. A line laid out in
    // that frame is mirrored inside its own box, which is the one place the
    // two axes have to be told apart.
    static bool line_over_at_block_start(css::WritingMode mode)
    {
        return mode != css::WritingMode::VerticalLr;
    }

    // Turns a subtree laid out in a vertical frame back into page
    // coordinates: what the frame called x is the page's y, and what it
    // called y is the page's x, running left from `block_edge` where the
    // lines stack leftwards and right from it where they do not.
    struct ToPage {
        // The frame the fragments end up in: the page itself at the root,
        // an outer box.s own frame when one writing mode sits inside
        // another. Styles are turned into it on the way through.
        css::WritingMode destination = css::WritingMode::HorizontalTb;
        bool flip_inline = false; // the inline axis runs up the page
        bool flip_block = false; // the lines stack towards the left
        float inline_edge = 0; // the page y of the frame's own origin, or of its far end
        float block_edge = 0;
    };

    float page_x(ToPage const& t, float block, float extent) const
    {
        return t.flip_block ? t.block_edge - block - extent : t.block_edge + block;
    }

    float page_y(ToPage const& t, float inline_at, float extent) const
    {
        return t.flip_inline ? t.inline_edge - inline_at - extent : t.inline_edge + inline_at;
    }

    // Turns the static positions recorded since serial `since` out of an
    // orthogonal flow, with the fragments, for the boxes left to a
    // containing block outside it: the point to where its block-start and
    // inline-start edges went (the block start being the box's right edge
    // where the lines stack leftward), and a static area whole, its axes
    // swapped. A point whose inline start went to the bottom keeps its top
    // there: a static position holds one end down the page.
    void turn_recorded(unsigned since, ToPage const& t) const
    {
        auto const turn = [&](std::vector<OutOfFlow>& list) {
            for (OutOfFlow& entry : list) {
                if (entry.serial < since)
                    continue;
                // Its style as the frame outside reads it, where it is placed.
                entry.style = style_in(t.destination, entry.style);
                if (entry.static_known) {
                    float const x = page_x(t, entry.static_y, 0);
                    float const y = page_y(t, entry.static_start, 0);
                    entry.static_start = x;
                    entry.static_y = y;
                    entry.static_rtl = t.flip_block;
                }
                if (entry.static_area_known) {
                    float const block = entry.static_area_bottom - entry.static_area_top;
                    float const inline_size = entry.static_area_right - entry.static_area_left;
                    float const x = page_x(t, entry.static_area_top, block);
                    float const y = page_y(t, entry.static_area_left, inline_size);
                    bool const across_reversed = entry.static_area_up != t.flip_block;
                    bool const down_reversed = entry.static_area_rtl != t.flip_inline;
                    entry.static_area_left = x;
                    entry.static_area_right = x + block;
                    entry.static_area_top = y;
                    entry.static_area_bottom = y + inline_size;
                    entry.static_area_rtl = across_reversed;
                    entry.static_area_up = down_reversed;
                    entry.static_area_turned = !entry.static_area_turned;
                    if (entry.static_area_flex) {
                        // The main axis turns with the page's: its end flips
                        // where the axis it now runs along does.
                        bool const flips = entry.static_flex_row ? t.flip_inline : t.flip_block;
                        auto const main = static_cast<SelfPlace>(entry.static_flex_main);
                        if (flips && main != SelfPlace::Center)
                            entry.static_flex_main = static_cast<std::uint8_t>(
                                main == SelfPlace::High ? SelfPlace::Low : SelfPlace::High);
                        if (entry.static_flex_row ? t.flip_block : t.flip_inline)
                            entry.static_flex_cross_reversed = !entry.static_flex_cross_reversed;
                        entry.static_flex_row = !entry.static_flex_row;
                    }
                }
            }
        };
        for (std::vector<OutOfFlow>& list : absolute_stack)
            turn(list);
        turn(fixed_boxes);
    }

    template <typename Node>
    void to_page(Node& fragment, ToPage const& t) const
    {
        edit_children(fragment, [&](auto& child) { to_page(child, t); });
        for (TextRun& run : fragment.runs) {
            // A run turned once already, by an orthogonal box inside this
            // frame, runs along the frame's block axis: `x` holds where it
            // starts on that axis and `baseline_y` the inline position, so
            // the block axis's flip lands on its extent, not its baseline.
            if (run.swapped) {
                float const x = page_x(t, run.x, run.width);
                float const y = page_y(t, run.baseline_y, 0);
                run.x = x;
                run.baseline_y = y;
            } else {
                float const y = page_y(t, run.x, run.width);
                float const x = page_x(t, run.baseline_y, 0);
                run.x = y;
                run.baseline_y = x;
            }
            run.swapped = !run.swapped;
            run.style = style_in(t.destination, run.style);
        }
        auto const turn_box = [&](auto& box) {
            float const x = page_x(t, box.y, box.height);
            float const y = page_y(t, box.x, box.width);
            float const width = box.height;
            float const height = box.width;
            box.x = x;
            box.y = y;
            box.width = width;
            box.height = height;
        };
        if (fragment.image) {
            turn_box(*fragment.image);
            if (fragment.image->drawn)
                turn_box(*fragment.image->drawn);
        }
        if (fragment.media_controls)
            turn_box(*fragment.media_controls);
        if (fragment.control) {
            if (fragment.control->caret_x)
                *fragment.control->caret_x = page_y(t, *fragment.control->caret_x, 0);
            // Across a turn the selection and the lines are not where
            // they were drawn: a turned field shows neither.
            fragment.control->selected.clear();
            fragment.control->misspelled.clear();
            fragment.control->lines.clear();
            fragment.control->focus_x.reset();
            turn_box(*fragment.control);
        }
        // A baseline is a coordinate on the block axis, and the two frames'
        // block axes are at right angles: what is a baseline in here is not
        // one out there, so it does not survive the turn.
        fragment.first_baseline.reset();
        fragment.last_baseline.reset();
        // Nor do the lines' own records: a turned block ends none of its
        // lines in an ellipsis.
        fragment.elision.reset();
        fragment.lines.clear();
        turn_box(fragment);
        fragment.style = style_in(t.destination, fragment.style);
    }

    // --- Inline collection ----------------------------------------------------

    // Collapses whitespace per the white-space mode and appends items.
    // css-text-3 §2.1: `text-transform` changes the text that is measured and
    // drawn, never the document. `capitalize` titlecases the first letter of
    // each word; a word carries on through an apostrophe, so "don't" keeps
    // its lowercase t. ⛔ Word starts are found within one text node, so a
    // word split across an inline box (`he<b>llo</b>`) is capitalized twice.
    // Whether a character has a case at all — what the Final_Sigma context
    // of Unicode's SpecialCasing.txt reads — and whether one is passed over
    // when that context is read: the marks, the invisible ones, and the
    // letter-like punctuation of an apostrophe or a stop inside a word.
    static bool is_cased(char32_t c)
    {
        return to_uppercase(c) != c || to_lowercase(c) != c;
    }
    static bool is_case_ignorable(char32_t c)
    {
        return is_combining_mark(c) || is_default_ignorable(c) || c == U'\'' || c == U'.' || c == U':'
            || c == U'^' || c == U'`' || c == 0x00A8 || c == 0x00AF || c == 0x00B4 || c == 0x00B7
            || c == 0x00B8 || c == 0x2018 || c == 0x2019 || c == 0x2024 || c == 0x2027;
    }
    // A capital sigma lowercased at the end of a word (SpecialCasing.txt,
    // Final_Sigma): with a cased letter before it and none after, it is
    // the final form ς, and σ anywhere else.
    static char32_t lowercased_sigma(std::u32string_view text, std::size_t at)
    {
        bool cased_before = false;
        for (std::size_t i = at; i-- > 0;) {
            if (is_case_ignorable(text[i]))
                continue;
            cased_before = is_cased(text[i]);
            break;
        }
        bool cased_after = false;
        for (std::size_t i = at + 1; i < text.size(); ++i) {
            if (is_case_ignorable(text[i]))
                continue;
            cased_after = is_cased(text[i]);
            break;
        }
        return cased_before && !cased_after ? 0x03C2 : 0x03C3;
    }

    static std::u32string transformed(std::u32string_view text, css::TextTransform transform)
    {
        // math-auto (MathML Core's transform): a text node of one character
        // is drawn as its mathematical italic form, a longer one as written.
        if (transform == css::TextTransform::MathAuto) {
            std::u32string lone(text);
            if (lone.size() == 1)
                lone[0] = to_math_italic(lone[0]);
            return lone;
        }
        std::u32string out;
        out.reserve(text.size());
        bool at_word_start = true;
        for (std::size_t i = 0; i < text.size(); ++i) {
            char32_t const c = text[i];
            switch (transform) {
            case css::TextTransform::None:
            case css::TextTransform::MathAuto:
                out.push_back(c);
                break;
            case css::TextTransform::Uppercase:
                out.push_back(to_uppercase(c));
                break;
            case css::TextTransform::Lowercase:
                out.push_back(c == 0x03A3 ? lowercased_sigma(text, i) : to_lowercase(c));
                break;
            case css::TextTransform::Capitalize: {
                bool const cased = is_cased(c);
                bool const in_word = cased || (c >= U'0' && c <= U'9') || is_combining_mark(c)
                    || c == U'\'' || c == U'’';
                out.push_back(at_word_start && cased ? to_titlecase(c) : c);
                at_word_start = !in_word;
                break;
            }
            }
        }
        return out;
    }

    // `source`: the text node `text` is the data of, which every item made
    // of it remembers (InlineItem::source).
    void append_text(std::u32string_view text, ComputedStyle const* style,
        std::vector<InlineItem>& items, dom::Element const* element, dom::Node const* source = nullptr) const
    {
        std::u32string const changed = style->text_transform == css::TextTransform::None
            ? std::u32string()
            : transformed(text, style->text_transform);
        if (style->text_transform != css::TextTransform::None)
            text = changed;
        WhiteSpace const mode = style->white_space;
        bool const preserve_spaces = mode == WhiteSpace::Pre || mode == WhiteSpace::PreWrap
            || mode == WhiteSpace::BreakSpaces;
        bool const preserve_newlines = preserve_spaces || mode == WhiteSpace::PreLine;

        std::u32string word;
        std::uint32_t word_from = 0;
        std::uint32_t at = 0; // the code point of the node's data being read
        auto const flush_word = [&] {
            if (!word.empty()) {
                items.push_back(InlineItem { InlineItem::Kind::Word, std::move(word), style, element });
                items.back().source = source;
                items.back().source_from = word_from;
                word = {};
            }
        };
        auto const add = [&](char32_t c) {
            if (word.empty())
                word_from = at;
            word.push_back(c);
        };
        for (std::size_t index = 0; index < text.size(); ++index) {
            char32_t const c = text[index];
            at = static_cast<std::uint32_t>(index);
            // Invisible by definition: no glyph, no advance — and, but for
            // the few the line breaker or the bidi algorithm reads, no say
            // in where a line ends or which way its text reads.
            if (is_default_ignorable(c) && !is_break_control(c) && !is_bidi_control(c))
                continue;
            bool const is_newline = c == U'\n';
            bool const is_space = c == U' ' || c == U'\t' || c == U'\f' || c == U'\r';
            if (is_newline && preserve_newlines) {
                flush_word();
                items.push_back(InlineItem { InlineItem::Kind::HardBreak, {}, style, element });
                continue;
            }
            if (preserve_spaces) {
                // Spaces are content. A tab stays itself in the text for the
                // bidi algorithm and is drawn as 8 spaces (see drawn_text).
                if (c == U'\t') {
                    add(c);
                    continue;
                }
                add(is_space || is_newline ? U' ' : c);
                continue;
            }
            if (is_space || is_newline) {
                flush_word();
                // A space after a space collapses, and neither a float
                // between them — out of the flow — nor the edge of an inline
                // box keeps them apart.
                std::size_t back = items.size();
                while (back > 0
                    && (items[back - 1].kind == InlineItem::Kind::Float
                        || items[back - 1].kind == InlineItem::Kind::BoxStart
                        || items[back - 1].kind == InlineItem::Kind::BoxEnd))
                    --back;
                if (back == 0 || items[back - 1].kind != InlineItem::Kind::Space) {
                    items.push_back(InlineItem { InlineItem::Kind::Space, U" ", style, element });
                    items.back().source = source;
                    items.back().source_from = at;
                }
                continue;
            }
            add(c);
        }
        flush_word();
    }

    // How much of a word ::first-letter wears (CSS 2.1 §5.12.2): the
    // punctuation in front of the first letter, the letter itself with the
    // marks that hang off it, and the punctuation right behind it. Zero when
    // there is nothing to dress — a word of punctuation with no letter after
    // it, or one that begins with a space the line kept (a no-break space,
    // an en or em space, a thin one), which is not selected and leaves the
    // letter behind it unselected too.
    static std::size_t first_letter_length(std::u32string_view word)
    {
        if (!word.empty() && is_first_letter_skipped(word[0]))
            return 0;
        std::size_t n = 0;
        while (n < word.size() && is_first_letter_punctuation(word[n]))
            ++n;
        if (n == word.size())
            return 0; // punctuation alone: the letter is not here
        ++n; // the letter
        while (n < word.size() && is_combining_mark(word[n]))
            ++n;
        while (n < word.size() && is_first_letter_punctuation(word[n]))
            ++n;
        return n;
    }

    // Whether a box would draw anything of its own: a colour behind it, a
    // picture, or a side with a visible line. An inline box that draws
    // nothing needs no fragment — which is most of them, on most pages.
    static bool paints_anything(ComputedStyle const& style)
    {
        auto const draws = [](css::BorderSide const& border) {
            return border.width > 0 && border.style != css::BorderStyle::None
                && border.style != css::BorderStyle::Hidden;
        };
        // An outline too — a focused link's focus ring among them — drawn
        // around each line's piece of the box (css-ui-4 §3.1).
        bool const outlined = style.outline.automatic
            || (style.outline.style != css::BorderStyle::None && style.outline.width > 0);
        return style.background_color.a != 0 || style.background_images || draws(style.border_top)
            || draws(style.border_right) || draws(style.border_bottom) || draws(style.border_left) || outlined
            || (style.box_shadow && !style.box_shadow->empty());
    }

    // Whether an inline box has to be painted as a unit of its own rather
    // than as the paint behind its line: a z-index puts it at a level of
    // its own, a transparency and a transform apply to everything inside
    // it at once, and a box that sticks is moved after layout by a pass
    // that shifts a fragment and whatever it holds. Each of those needs
    // the box's words to travel with the box, which is what packing does.
    // A relative offset alone does not: §9.4.3 already moves the line's
    // content in place, and leaving such a box in the flow keeps the paint
    // order every page depends on today.
    static bool inline_box_makes_layer(ComputedStyle const& style)
    {
        return (style.positioned() && style.z_index.has_value()) || style.effects_stack()
            || style.position == css::Position::Sticky;
    }

    // What an inline box's edge takes on the line where it opens or closes:
    // its margin, border and padding on that side (CSS 2.1 §8.4 — the
    // vertical ones take no room, the horizontal ones do). A box broken over
    // several lines has these at its two ends only. The side it opens on is
    // the one its own direction starts from: the left for ltr, the right
    // for rtl (§8.6).
    float inline_edge(ComputedStyle const& style, bool opening, float containing_width) const
    {
        bool const left = opening == (style.direction != css::Direction::Rtl);
        return left ? resolve(style.margin_left, containing_width) + style.border_left.width
                + resolve(style.padding_left, containing_width)
                    : resolve(style.margin_right, containing_width) + style.border_right.width
                + resolve(style.padding_right, containing_width);
    }

    // A word that is punctuation from end to end: it leads into the letter
    // the next word holds, and comes along with it.
    static bool is_all_punctuation(std::u32string_view word)
    {
        if (word.empty())
            return false;
        for (char32_t const c : word) {
            if (!is_first_letter_punctuation(c))
                return false;
        }
        return true;
    }

    // The style the first letter actually wears. The pseudo-element's own
    // style cascaded from the block, but the spec's fictional start tag goes
    // inside the inline boxes around the letter — so an inherited property
    // the ::first-letter rules did not set comes from the box the letter was
    // written in, not from the block. A property the rules did set differs
    // from the block's own value, which is what the cascade started from.
    ComputedStyle const* first_letter_style(ComputedStyle const& letter, ComputedStyle const& block,
        ComputedStyle const* written_in) const
    {
        if (!written_in || written_in == &block)
            return &letter;
        auto const key = std::make_pair(&letter, written_in);
        if (auto const it = first_letter_styles.find(key); it != first_letter_styles.end())
            return it->second.get();
        std::shared_ptr<ComputedStyle> merged = owned_copy(letter);
        auto const take = [&](auto member) {
            if (letter.*member == block.*member)
                merged.get()->*member = written_in->*member;
        };
        take(&ComputedStyle::color);
        take(&ComputedStyle::font_size);
        take(&ComputedStyle::font_weight);
        take(&ComputedStyle::font_style);
        take(&ComputedStyle::font_synthesis_weight);
        take(&ComputedStyle::font_synthesis_style);
        take(&ComputedStyle::font_family);
        take(&ComputedStyle::line_height);
        take(&ComputedStyle::white_space);
        take(&ComputedStyle::visibility);
        first_letter_styles.emplace(key, merged);
        return merged.get();
    }

    // Dresses the first letter of a block's first line in what
    // ::first-letter asked for: the run is cut out of the word that holds it
    // and becomes an item of its own, carrying the pseudo-element's style so
    // that line layout treats it as the inline box the spec's fictional tag
    // sequence describes. Leading spaces and out-of-flow boxes are stepped
    // over; anything else that puts something on a line — a picture, a
    // control, an atomic box — means the block has no first letter to dress.
    // Returns whether this run settled the question: false only when it held
    // nothing but spaces and out-of-flow boxes, so the first line is still to
    // come and a later run gets the offer.
    bool apply_first_letter(std::vector<InlineItem>& items, ComputedStyle const& block) const
    {
        ComputedStyle const* const asked = block.first_letter.get();
        if (!asked)
            return true;
        std::size_t first = 0;
        for (; first < items.size(); ++first) {
            InlineItem::Kind const kind = items[first].kind;
            if (kind != InlineItem::Kind::Space && kind != InlineItem::Kind::Float
                && kind != InlineItem::Kind::Absolute && kind != InlineItem::Kind::BoxStart
                && kind != InlineItem::Kind::BoxEnd)
                break;
        }
        if (first == items.size())
            return false;
        // A word of nothing but punctuation — an opening quotation mark a
        // ::before put there, say — leads into the letter, which the next
        // word holds: the run takes those words whole and carries on, past
        // the edges of any inline box written between them.
        std::vector<std::size_t> leading;
        std::size_t last = first;
        while (last < items.size()) {
            InlineItem::Kind const kind = items[last].kind;
            if (kind == InlineItem::Kind::BoxStart || kind == InlineItem::Kind::BoxEnd) {
                ++last;
                continue;
            }
            if (kind != InlineItem::Kind::Word || !is_all_punctuation(items[last].text))
                break;
            leading.push_back(last);
            ++last;
        }
        if (last == items.size() || items[last].kind != InlineItem::Kind::Word)
            return true; // no letter to dress: nothing but punctuation, or a box
        std::size_t const cut = first_letter_length(items[last].text);
        if (cut == 0)
            return true; // a space the line kept starts it: nothing is dressed
        ComputedStyle const* const letter = first_letter_style(*asked, block, items[last].style);
        for (std::size_t const i : leading)
            items[i].style = first_letter_style(*asked, block, items[i].style);
        InlineItem head = items[last];
        head.style = letter;
        head.text = items[last].text.substr(0, cut);
        // initial-letter applies to the first letter of a block container
        // (§7.3.1), not to one that is floated away.
        if (letter->initial_letter.size >= 1 && !is_floating(*letter)) {
            head.initial_letter = true;
            for (std::size_t const i : leading)
                items[i].initial_letter = true;
        }
        if (cut == items[last].text.size()) {
            items[last] = std::move(head);
            return true;
        }
        items[last].text.erase(0, cut);
        items[last].source_from += static_cast<std::uint32_t>(cut);
        items.insert(items.begin() + static_cast<std::ptrdiff_t>(last), std::move(head));
        return true;
    }

    static css::GeneratedBox const* before_of(ComputedStyle const* style)
    {
        return style && style->generated && style->generated->before ? &*style->generated->before
                                                                       : nullptr;
    }

    static css::GeneratedBox const* after_of(ComputedStyle const* style)
    {
        return style && style->generated && style->generated->after ? &*style->generated->after
                                                                      : nullptr;
    }

    // The generated box a (element, style) pair names, when the style is
    // one of the element's own ::before or ::after styles: the block and
    // float machinery then lays the box out from its text rather than from
    // the element's children.
    css::GeneratedBox const* generated_box_of(dom::Element const& element,
        ComputedStyle const& style) const
    {
        ComputedStyle const* const own = style_of(element);
        if (!own || !own->generated)
            return nullptr;
        if (own->generated->before && &own->generated->before->style == &style)
            return &*own->generated->before;
        if (own->generated->after && &own->generated->after->style == &style)
            return &*own->generated->after;
        return nullptr;
    }

    // A ::before or ::after box among inline items: its text in its own
    // style; a floated one rides as a float; an inline-block one is one
    // atomic box; a block-level one takes lines of its own, as a block
    // inside inline content does.
    void append_generated(css::GeneratedBox const& box, dom::Element const& element,
        std::vector<InlineItem>& items) const
    {
        if (is_contents(box.style)) {
            // No box of its own: only its text, in its style.
            std::u32string const text = decode_utf8(box.text);
            if (!text.empty())
                append_text(text, &box.style, items, &element);
            return;
        }
        if (box.style.out_of_flow()) {
            // Absolutely positioned: out of the line, placed from where it
            // would have been, as an element child is.
            items.push_back(InlineItem { InlineItem::Kind::Absolute, {}, &box.style, &element });
            return;
        }
        if (is_floating(box.style)) {
            items.push_back(InlineItem { InlineItem::Kind::Float, {}, &box.style, &element });
            return;
        }
        if (is_atomic_inline(box.style)) {
            // An inline-block (or inline-flex, inline-grid, inline-table)
            // generated box is one box on the line, laid out as a block from
            // its text and sized as its style says, as an element's is.
            std::size_t const at = items.size();
            items.push_back(InlineItem { InlineItem::Kind::Block, {}, &box.style, &element });
            mark_aligned(items, at, box.style, moves_content(box.style));
            return;
        }
        bool const block = is_block_level(box.style);
        if (block)
            items.push_back(InlineItem { InlineItem::Kind::SoftBreak, {}, &box.style, &element });
        std::size_t const first = items.size();
        // An inline generated box is an inline box like any other: its own
        // margin, border and padding are its, not the element's.
        if (!block)
            items.push_back(InlineItem { InlineItem::Kind::BoxStart, {}, &box.style, &element });
        std::u32string const text = decode_utf8(box.text);
        if (!text.empty())
            append_text(text, &box.style, items, &element);
        if (!block) {
            items.push_back(InlineItem { InlineItem::Kind::BoxEnd, {}, &box.style, &element });
            mark_aligned(items, first, box.style, moves_content(box.style));
        }
        if (block)
            items.push_back(InlineItem { InlineItem::Kind::SoftBreak, {}, &box.style, &element });
    }

    // Collects the inline items of `node`'s content: its generated boxes
    // around its children (`inherited` is the node's own style).
    void collect_inline(dom::Node const& node, ComputedStyle const* inherited,
        std::vector<InlineItem>& items) const
    {
        dom::Element const* const owner
            = node.is_element() ? static_cast<dom::Element const*>(&node) : nullptr;
        std::vector<dom::Node const*> const children(dom::flat_children(node).begin(), dom::flat_children(node).end());
        collect_inline_nodes(children, owner, inherited, items, false);
    }

    // The same over a run of nodes: an element's children, or what an
    // anonymous box holds (`anonymous`: no generated boxes of its own).
    void collect_inline_nodes(std::vector<dom::Node const*> const& children, dom::Element const* owner,
        ComputedStyle const* inherited, std::vector<InlineItem>& items, bool anonymous) const
    {
        if (owner && !anonymous) {
            if (css::GeneratedBox const* const before = before_of(inherited))
                append_generated(*before, *owner, items);
        }
        for (std::size_t i = 0; i < children.size(); ++i) {
            dom::Node const* child = children[i];
            if (hidden_by_details(*child))
                continue;
            if (child->is_text()) {
                std::u32string const text = decode_utf8(static_cast<dom::Text const*>(child)->data);
                if (!text.empty())
                    append_text(text, text_style(*child, inherited), items, owner, child);
                continue;
            }
            if (!child->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*child);
            ComputedStyle const* style = style_of(element);
            if (!style || style->display == Display::None)
                continue;
            if (is_contents(*style) && !holds_only_table_parts(element)) {
                // No inline box: its generated boxes and children join the
                // line here, its text in its own style.
                collect_inline(element, style, items);
                continue;
            }
            if (starts_table_run(element, *style)) {
                // A run of table parts in inline content: an anonymous
                // inline-table around them, one atomic box on the line.
                InlineItem item(InlineItem::Kind::Table, {}, &anonymous_style(*inherited, Display::InlineTable),
                    owner);
                item.nodes = table_run(children, i);
                items.push_back(std::move(item));
                continue;
            }
            if (style->out_of_flow()) {
                // Out of the line; the line layout records where it would
                // have stood.
                items.push_back(InlineItem { InlineItem::Kind::Absolute, {}, style, &element });
                continue;
            }
            if (is_floating(*style)) {
                items.push_back(InlineItem { InlineItem::Kind::Float, {}, style, &element });
                continue;
            }
            std::size_t const first = items.size();
            if (drawn_whole(element)) {
                items.push_back(InlineItem { InlineItem::Kind::Control, {}, style, &element });
            } else if (is_block_level(*style)) {
                // A block inside inline content takes lines of its own; a
                // block-level picture (an image link's <img> is one, as a
                // rule) is a line of its own rather than nothing, since it
                // has no children to collect.
                items.push_back(InlineItem { InlineItem::Kind::SoftBreak, {}, style, &element });
                if (shows_replaced(element))
                    append_image(element, style, items);
                else
                    collect_inline(element, style, items);
                items.push_back(InlineItem { InlineItem::Kind::SoftBreak, {}, style, &element });
                continue; // a block has no inline box to align
            } else if (element.is_html("br")) {
                InlineItem item(InlineItem::Kind::HardBreak, {}, inherited, &element);
                item.clear = break_clear(element, *style);
                items.push_back(std::move(item));
            } else if (shows_replaced(element)) {
                append_image(element, style, items);
            } else if (atomic_inline_box(element, *style)) {
                // One box on the line, laid out as a block inside.
                items.push_back(InlineItem { InlineItem::Kind::Block, {}, style, &element });
            } else {
                items.push_back(InlineItem { InlineItem::Kind::BoxStart, {}, style, &element });
                collect_inline(element, style, items);
                items.push_back(InlineItem { InlineItem::Kind::BoxEnd, {}, style, &element });
            }
            mark_aligned(items, first, *style, moves_content(*style));
        }
        if (owner && !anonymous) {
            if (css::GeneratedBox const* const after = after_of(inherited))
                append_generated(*after, *owner, items);
        }
    }

    // --- Form controls ----------------------------------------------------------

    // A control's box and what it shows, before it is placed.
    struct ControlSpec {
        ReplacedSize size; // the border box
        Fragment::ControlBox box; // kind and state; the position is filled at placement
        std::u32string shown; // the text drawn inside, cut to what fits
        std::u32string full; // the whole of it, and the caret within that
        std::size_t full_caret = 0;
        std::size_t full_anchor = 0; // the selection's other end
        std::size_t shown_from = 0; // where in `full` a field's `shown` starts
        std::size_t first_hint = 0; // where it was scrolled to before (ControlState::first_shown)
        ControlState const* state = nullptr;
        std::u32string composing; // an input method's text, not yet part of the value
        std::size_t caret = 0; // an index into `shown`
        bool caret_visible = false;
        bool centered = false; // buttons center their caption
        bool placeholder = false; // `shown` is the field's placeholder, not a value
        bool show_selection = false; // focused, editable text: the selection is drawn
        // The author's padding, inside the border box like the control's own
        // edges: what the text stands in from.
        float pad_left = 0;
        float pad_right = 0;
        float pad_top = 0;
        float pad_bottom = 0;
        std::size_t preedit_from = 0; // an input method's composing text within `shown`
        std::size_t preedit_length = 0;
        float button_width = 0; // a file input's button
        std::u32string status; // and what it says was chosen
    };

    ControlSpec control_spec(dom::Element const& element, ComputedStyle const& style,
        float containing_width) const
    {
        ControlSpec spec;
        ControlKind const kind = control_kind(element);
        spec.box.kind = kind;
        spec.box.disabled = element.has_attribute("disabled");
        spec.box.focused = controls && controls->focused == &element;
        spec.box.checked = control_checked(element, controls);
        ControlState const* state = controls ? controls->find(element) : nullptr;
        float const glyph = measure(style, U"0");
        float const line = line_height_of(style);
        float const scale = device_scale > 0 ? device_scale : 1.0f;
        float const edges = 6 * scale; // a 1px border and 2px of padding each side
        ReplacedSize intrinsic { 0, line + edges };
        std::u32string text = decode_utf8(control_caption(element, controls));
        // A field with nothing in it shows its placeholder until something
        // is typed or composed into it (HTML §4.10.5.3.10); a line break in
        // an input's is no part of it.
        bool const composing_here = controls && controls->preedit_owner == &element && !controls->preedit.empty();
        if (is_text_kind(kind) && text.empty() && !composing_here) {
            if (dom::Attr const* const hint = element.find_attribute("placeholder"); hint && !hint->value.empty()) {
                text = decode_utf8(hint->value);
                if (kind != ControlKind::TextArea)
                    std::erase_if(text, [](char32_t c) { return c == U'\n' || c == U'\r'; });
                spec.placeholder = !text.empty();
            }
        }
        switch (kind) {
        case ControlKind::Text:
        case ControlKind::Password: {
            int const size = std::max(1, attribute_int(element, "size", 20));
            intrinsic.width = static_cast<float>(size) * glyph + edges;
            if (kind == ControlKind::Password && !spec.placeholder)
                text.assign(text.size(), U'•');
            break;
        }
        case ControlKind::TextArea: {
            int const cols = std::max(1, attribute_int(element, "cols", 20));
            int const rows = std::max(1, attribute_int(element, "rows", 2));
            intrinsic.width = static_cast<float>(cols) * glyph + edges;
            intrinsic.height = static_cast<float>(rows) * line + edges;
            break;
        }
        case ControlKind::Submit:
        case ControlKind::Button:
            intrinsic.width = measure(style, text) + 18 * scale; // 8px of padding and the border each side
            spec.centered = true;
            break;
        case ControlKind::File: {
            // Chrome's look: a "Choose File" button, then what was chosen —
            // "No file chosen", the file's name, or how many — in room for
            // the first of those (a longer name is cut with an ellipsis).
            spec.button_width = measure(style, text) + 18 * scale;
            std::size_t const count = state ? state->files.size() : 0;
            spec.status = count == 0 ? (element.has_attribute("multiple") ? U"No files chosen" : U"No file chosen")
                : count == 1        ? decode_utf8(state->files.front().name)
                                    : decode_utf8(std::to_string(count) + " files");
            intrinsic.width = spec.button_width + 6 * scale
                + measure(style, element.has_attribute("multiple") ? U"No files chosen" : U"No file chosen") + 4 * scale;
            spec.centered = true;
            break;
        }
        case ControlKind::Checkbox:
        case ControlKind::Radio:
            intrinsic = ReplacedSize { 13 * scale, 13 * scale };
            break;
        case ControlKind::Select: {
            float widest = 0;
            for (std::string const& label : select_options(element, controls).labels)
                widest = std::max(widest, measure(style, decode_utf8(label)));
            intrinsic.width = widest + 20 * scale + edges; // room for the arrow
            break;
        }
        case ControlKind::Hidden:
            break;
        }
        // Padding the author gives a control makes it that much larger, as
        // it does any box: the built-in edges stand for the padding and the
        // border a browser's own sheet gives one, and an author's padding is
        // more than those. A checkbox and a radio button have none.
        bool const padded = kind != ControlKind::Checkbox && kind != ControlKind::Radio && kind != ControlKind::Hidden;
        if (padded) {
            spec.pad_left = std::max(0.0f, resolve(style.padding_left, containing_width));
            spec.pad_right = std::max(0.0f, resolve(style.padding_right, containing_width));
            spec.pad_top = std::max(0.0f, resolve(style.padding_top, containing_width));
            spec.pad_bottom = std::max(0.0f, resolve(style.padding_bottom, containing_width));
            intrinsic.width += spec.pad_left + spec.pad_right;
            intrinsic.height += spec.pad_top + spec.pad_bottom;
        }
        // A control's own border and padding are inside the size reported
        // here, so a border-box size names that whole box; a content-box one
        // — what a size written for a field is, unless the author says — is
        // the box without the author's padding, which then comes on top.
        spec.size
            = sized_box(element, style, intrinsic, containing_width, false, std::nullopt, true).value_or(intrinsic);
        if (padded && style.box_sizing == css::BoxSizing::ContentBox) {
            if (!style.width.is_auto())
                spec.size.width += spec.pad_left + spec.pad_right;
            if (!style.height.is_auto())
                spec.size.height += spec.pad_top + spec.pad_bottom;
        }

        spec.show_selection = spec.box.focused && is_text_kind(kind) && !spec.placeholder;
        spec.full = std::move(text);
        spec.state = state;
        {
            dom::forms::TextSelection const selection = spec.placeholder || !state
                ? dom::forms::TextSelection {}
                : state->selection_in(spec.full.size());
            spec.full_caret = selection.focus();
            spec.full_anchor = selection.anchor();
            spec.first_hint = state ? state->first_shown : 0;
        }
        // An input method's composing text sits at the caret: part of what
        // is shown, none of the value, and the caret moves past it.
        if (composing_here && is_text_kind(kind) && !spec.box.disabled)
            spec.composing = decode_utf8(controls->preedit);
        fit_control_text(spec, style);
        return spec;
    }

    // Cuts a control's text to the room its box has: a caption loses its
    // tail, a field being edited loses its head so the caret stays in view.
    // From the whole text each time, so whoever gives the box another width
    // than it asked for — a flex line, a box stretched between two edges —
    // calls it again.
    void fit_control_text(ControlSpec& spec, ComputedStyle const& style) const
    {
        ControlKind const kind = spec.box.kind;
        std::u32string_view const text = spec.full;
        // The room for text: the edges, plus the arrow of a select or the
        // caret's own pixel or two in a field.
        // A sixty-fourth of a pixel is given away, as a line's fit is: a
        // width read back from the computed style and set again is the
        // same width to six digits, and must hold the same text.
        float const inner = std::max(0.0f,
            spec.size.width - spec.pad_left - spec.pad_right
                - (kind == ControlKind::Select ? 26.0f : spec.centered ? 2.0f : 8.0f))
            + 1.0f / 64;
        std::size_t first = 0;
        std::size_t last = text.size();
        if (kind != ControlKind::TextArea) {
            float const composing = spec.composing.empty() ? 0.0f : measure(style, spec.composing);
            auto const width = [&](std::size_t from, std::size_t to) {
                return measure(style, text.substr(from, to - from)) + composing;
            };
            if (spec.box.focused && !spec.centered && !spec.placeholder) {
                // A field being typed into is scrolled as little as keeps its
                // caret in view, from where it was (as every engine scrolls
                // one): the fewest first characters left out that let the
                // text up to the caret fit, and room at the end given back.
                std::size_t const caret = std::min(spec.full_caret, text.size());
                first = std::min(spec.first_hint, caret);
                if (width(first, caret) > inner) {
                    std::size_t low = first;
                    std::size_t high = caret;
                    while (low < high) {
                        std::size_t const middle = low + (high - low) / 2;
                        if (width(middle, caret) > inner)
                            low = middle + 1;
                        else
                            high = middle;
                    }
                    first = low;
                } else if (first > 0 && width(first, text.size()) < inner) {
                    std::size_t low = 0;
                    std::size_t high = first;
                    while (low < high) {
                        std::size_t const middle = low + (high - low) / 2;
                        if (width(middle, text.size()) > inner)
                            low = middle + 1;
                        else
                            high = middle;
                    }
                    first = low;
                }
                if (spec.state)
                    spec.state->first_shown = first;
                // What is past the caret is shown as far as it fits.
                std::size_t low = caret;
                std::size_t high = text.size();
                while (low < high) {
                    std::size_t const middle = low + (high - low + 1) / 2;
                    if (width(first, middle) > inner)
                        high = middle - 1;
                    else
                        low = middle;
                }
                last = std::max(low, caret);
            } else {
                // A field not being typed into shows its value from the start,
                // as a caption is shown.
                std::size_t low = 0;
                std::size_t high = text.size();
                while (low < high) {
                    std::size_t const middle = low + (high - low + 1) / 2;
                    if (width(0, middle) - composing > inner)
                        high = middle - 1;
                    else
                        low = middle;
                }
                last = low;
            }
        }
        spec.shown = std::u32string(text.substr(first, last - first));
        spec.shown_from = first;
        spec.caret = spec.placeholder ? 0 : std::min(spec.full_caret > first ? spec.full_caret - first : 0, spec.shown.size());
        spec.caret_visible = spec.box.focused && is_text_kind(kind) && !spec.box.disabled;
        spec.preedit_from = 0;
        spec.preedit_length = 0;
        if (!spec.composing.empty() && kind != ControlKind::TextArea) {
            spec.shown.insert(spec.caret, spec.composing);
            spec.preedit_from = spec.caret;
            spec.preedit_length = spec.composing.size();
            spec.caret += spec.composing.size();
        }
    }

    // A textarea's text broken into the lines it shows (§4.10.11: soft
    // wrapping, as `overflow-wrap: break-word` has it): each hard line at
    // the last break opportunity that fits, and within a word that is
    // wider than the box. Spaces at a line's end hang. [from, to) in code
    // points of `text`; a line's `to` leaves out its line feed.
    std::vector<std::pair<std::size_t, std::size_t>> wrap_textarea(std::u32string_view text, ComputedStyle const& style,
        float inner) const
    {
        std::vector<std::pair<std::size_t, std::size_t>> lines;
        std::size_t start = 0;
        while (true) {
            std::size_t const end = std::min(text.find(U'\n', start), text.size());
            std::u32string_view const hard = text.substr(start, end - start);
            if (hard.empty() || inner <= 0 || measure(style, hard) <= inner) {
                lines.push_back({ start, end });
            } else {
                std::vector<LineBreak> const breaks = line_break_opportunities(hard);
                std::size_t from = 0;
                while (from < hard.size()) {
                    // The longest run from `from` that fits, ending at a break
                    // (its trailing spaces hang), else as many letters as fit.
                    auto const fits = [&](std::size_t to) {
                        std::size_t visible = to;
                        while (visible > from && (hard[visible - 1] == U' ' || hard[visible - 1] == U'\t'))
                            --visible;
                        return measure(style, hard.substr(from, visible - from)) <= inner;
                    };
                    std::size_t chosen = 0;
                    if (fits(hard.size())) {
                        chosen = hard.size();
                    } else {
                        for (std::size_t to = hard.size(); to > from; --to) {
                            if (to < hard.size() && breaks[to] == LineBreak::Allowed && fits(to)) {
                                chosen = to;
                                break;
                            }
                        }
                    }
                    if (chosen <= from) {
                        std::size_t low = from + 1;
                        std::size_t high = hard.size();
                        while (low < high) {
                            std::size_t const middle = low + (high - low + 1) / 2;
                            if (measure(style, hard.substr(from, middle - from)) <= inner)
                                low = middle;
                            else
                                high = middle - 1;
                        }
                        chosen = low;
                    }
                    lines.push_back({ start + from, start + chosen });
                    from = chosen;
                }
            }
            if (end >= text.size())
                break;
            start = end + 1;
        }
        return lines;
    }

    // A <button>'s box once its contents are laid out (HTML §15.5.2, button
    // layout): what it holds stands in the middle of its content box when
    // there is room over (a flow of its own — a flex or grid button aligns
    // its items itself), its baseline is its first line's or else the foot
    // of its content box, and it is the control it acts as, which is what
    // the painter draws its face from and what hit testing reaches.
    void finish_button(Box& fragment, dom::Element const& element, ComputedStyle const& style,
        float content_y, float used_height, float natural_height, bool centre) const
    {
        if (centre && used_height > natural_height) {
            float const dy = (used_height - natural_height) / 2.0f;
            for (BoxLink& child : fragment.children.links())
                child.shift(0, dy);
            for (BoxLink& child : fragment.skipped.links())
                child.shift(0, dy);
            for (TextRun& run : fragment.runs)
                run.baseline_y += dy;
            for (Fragment::LineBox& line : fragment.lines) {
                line.baseline += dy;
                line.top += dy;
                line.bottom += dy;
            }
            for (Fragment::ColumnRule& rule : fragment.column_rules) {
                rule.top += dy;
                rule.bottom += dy;
            }
            if (fragment.first_baseline)
                *fragment.first_baseline += dy;
            if (fragment.last_baseline)
                *fragment.last_baseline += dy;
        }
        if (!fragment.first_baseline)
            fragment.first_baseline = content_y + used_height;
        if (!fragment.last_baseline)
            fragment.last_baseline = content_y + used_height;
        Fragment::ControlBox control;
        control.kind = control_kind(element);
        control.x = fragment.x;
        control.y = fragment.y;
        control.width = fragment.width;
        control.height = fragment.height;
        control.disabled = element.has_attribute("disabled");
        control.focused = controls && controls->focused == &element;
        control.contents = true;
        control.themed = style.appearance != css::Appearance::None && !style.author_decorated;
        fragment.control = control;
    }

    // The spell checker's marks on one shown line of a text control: each
    // misspelled word's part of [from, to), under its letters, a little below
    // the baseline — but not the word the caret is in while it is typed.
    static void add_misspelled(Fragment::ControlBox& control, ControlSpec const& spec, std::size_t from, std::size_t to,
        std::vector<float> const& stops, float baseline)
    {
        if (!spec.state || spec.placeholder || spec.box.kind == ControlKind::Password || stops.empty())
            return;
        for (auto const& [start, end] : spec.state->misspelled) {
            if (spec.box.focused && spec.full_caret >= start && spec.full_caret <= end)
                continue;
            std::size_t const a = std::max(start, from);
            std::size_t const b = std::min(end, to);
            if (a >= b || a - from >= stops.size() || b - from >= stops.size())
                continue;
            control.misspelled.push_back({ stops[a - from], stops[b - from], baseline + 1, baseline + 4 });
        }
    }

    // Gives a placed fragment a control's box and the runs of its text.
    void fill_control(Box& box, ControlSpec const& spec, ComputedStyle const& style) const
    {
        Fragment::ControlBox control = spec.box;
        control.x = box.x;
        control.y = box.y;
        control.width = box.width;
        control.height = box.height;
        float const line = line_height_of(style);
        float const ascent = ascent_in_line(style);
        text::FontStack const* const stack = &fonts_for(style);
        // The text sits inside the built-in frame; a field whose border the
        // page wrote has its CSS border there instead.
        bool const own_frame = style.author_border
            && (spec.box.kind == ControlKind::Text || spec.box.kind == ControlKind::Password
                || spec.box.kind == ControlKind::TextArea);
        float const inset_left = own_frame ? style.border_left.width : 4.0f;
        float const inset_top = own_frame ? style.border_top.width : 3.0f;
        float const inset_bottom = own_frame ? style.border_bottom.width : 2.0f;
        if (spec.box.kind != ControlKind::TextArea) {
            control.pad_top = spec.pad_top;
            control.pad_bottom = spec.pad_bottom;
        }
        // Where a caret stands at each place in a line of the field: shaped
        // whole as it is drawn, a ligature's room shared out, a character
        // that reads right to left met at its right edge (RunGlyphs.h).
        auto const stops_of = [&](std::u32string_view text, float x) {
            std::vector<float> stops;
            stops.reserve(text.size() + 1);
            if (!fonts_for(style).builtin_alone()) {
                for (float const stop : caret_stops(*fonts_for(style).shape(text, shaping_for(style, false, true))))
                    stops.push_back(x + stop);
                return stops;
            }
            for (std::size_t i = 0; i <= text.size(); ++i)
                stops.push_back(x + (i == 0 ? 0.0f : measure(style, text.substr(0, i))));
            return stops;
        };
        // The same at one place of a single-line field's shown text.
        auto const caret_x_at = [&](std::u32string_view text, std::size_t at) {
            if (fonts_for(style).builtin_alone())
                return measure(style, text.substr(0, at));
            std::vector<float> const stops = caret_stops(*fonts_for(style).shape(text, shaping_for(style, false, true)));
            return stops[std::min(at, stops.size() - 1)];
        };
        std::size_t const sel_start = std::min(spec.full_caret, spec.full_anchor);
        std::size_t const sel_end = std::max(spec.full_caret, spec.full_anchor);
        bool const selecting = spec.show_selection && sel_start < sel_end;
        if (spec.box.kind == ControlKind::TextArea) {
            // The soft-wrapped lines, as many as fit from the first one shown:
            // that one moved only as far as keeps a focused caret in view.
            float const text_x = box.x + inset_left + spec.pad_left;
            // Lines wrap at the content box's width; the caret at a full
            // line's end stands in the edge beyond it, as in every engine.
            float const inner = std::max(0.0f, box.width - inset_left - spec.pad_left - spec.pad_right - (own_frame ? style.border_right.width : 4.0f));
            float const top = box.y + inset_top + spec.pad_top;
            float const room = box.y + box.height - inset_bottom - spec.pad_bottom - top;
            // (A box with no room at all — padding past its height — still shows one.)
            std::size_t const rows = std::max<std::size_t>(1, static_cast<std::size_t>(std::max(0.0f, std::floor(room / std::max(1.0f, line)))));
            // The composing text is drawn where the caret is, part of the line.
            std::u32string text = spec.full;
            std::size_t const composing = spec.composing.size();
            if (composing > 0)
                text.insert(std::min(spec.full_caret, text.size()), spec.composing);
            std::vector<std::pair<std::size_t, std::size_t>> const lines = wrap_textarea(text, style, inner);
            std::size_t const caret = std::min(spec.full_caret + composing, text.size());
            std::size_t caret_line = 0;
            for (std::size_t i = 0; i < lines.size(); ++i) {
                if (lines[i].first <= caret)
                    caret_line = i;
            }
            std::size_t first = std::min(spec.first_hint, lines.empty() ? 0 : lines.size() - 1);
            if (spec.box.focused && !spec.placeholder) {
                if (caret_line < first)
                    first = caret_line;
                else if (caret_line >= first + rows)
                    first = caret_line + 1 - rows;
            }
            if (spec.state)
                spec.state->first_shown = first;
            control.line_count = lines.size();
            control.rows_shown = rows;
            // A value index of the shown text, past the composing text.
            auto const value_index = [&](std::size_t at) {
                std::size_t const caret_at = std::min(spec.full_caret, spec.full.size());
                if (composing == 0 || at <= caret_at)
                    return at;
                return at < caret_at + composing ? caret_at : at - composing;
            };
            for (std::size_t i = first; i < lines.size() && i < first + rows; ++i) {
                float const line_top = top + static_cast<float>(i - first) * line;
                float const baseline = line_top + ascent;
                std::u32string_view const shown = std::u32string_view(text).substr(lines[i].first, lines[i].second - lines[i].first);
                if (!shown.empty()) {
                    box.runs.push_back(TextRun { text_x, baseline, std::u32string(shown), &style, box.element, stack, measure(style, shown) });
                    box.runs.back().placeholder = spec.placeholder;
                }
                if (spec.placeholder)
                    continue;
                if (!spec.box.focused) {
                    // Where the line is, without its stops: what a drop onto a
                    // field that has no focus finds its place by.
                    if (spec.state && !spec.state->misspelled.empty())
                        add_misspelled(control, spec, value_index(lines[i].first), value_index(lines[i].second), stops_of(shown, text_x), line_top + ascent);
                    control.lines.push_back({ value_index(lines[i].first), value_index(lines[i].second), line_top, line_top + line, {} });
                    continue;
                }
                std::vector<float> stops = stops_of(shown, text_x);
                if (composing > 0 && i == caret_line) {
                    std::size_t const from = std::min(spec.full_caret, text.size()) - lines[i].first;
                    if (from <= shown.size())
                        control.preedit_span = std::pair<float, float> { stops[from], stops[std::min(from + composing, shown.size())] };
                }
                if (selecting) {
                    std::size_t const a = std::max(value_index(lines[i].first), sel_start);
                    std::size_t const b = std::min(value_index(lines[i].second), sel_end);
                    // A selection that goes on past the line's end shows a
                    // little of itself there, as every engine marks the
                    // line break it takes in.
                    bool const past = sel_end > value_index(lines[i].second) && i + 1 < lines.size();
                    if (a < b || (past && a <= b)) {
                        float const x0 = stops[std::min(a - std::min(a, value_index(lines[i].first)), stops.size() - 1)];
                        float x1 = stops[std::min(b - std::min(b, value_index(lines[i].first)), stops.size() - 1)];
                        if (past)
                            x1 += measure(style, U" ");
                        control.selected.push_back({ x0, x1, line_top, line_top + line });
                    }
                }
                add_misspelled(control, spec, value_index(lines[i].first), value_index(lines[i].second), stops, line_top + ascent);
                if (spec.caret_visible && i == caret_line)
                    control.focus_x = stops[std::min(caret - lines[i].first, stops.size() - 1)];
                if (spec.caret_visible && !selecting && i == caret_line) {
                    control.caret_x = stops[std::min(caret - lines[i].first, stops.size() - 1)];
                    control.caret_top = line_top;
                    control.caret_bottom = line_top + line;
                }
                control.lines.push_back({ value_index(lines[i].first), value_index(lines[i].second), line_top, line_top + line, std::move(stops) });
            }
            if (spec.caret_visible && spec.placeholder) {
                control.focus_x = text_x;
                control.caret_x = text_x;
                control.caret_top = top;
                control.caret_bottom = top + line;
            }
        } else if (spec.box.kind == ControlKind::File) {
            // The caption centered in the button; what was chosen after it,
            // cut with an ellipsis to the room left.
            float const button = std::min(spec.button_width, box.width);
            float const caption_x = box.x + (button - measure(style, spec.shown)) / 2.0f;
            float const baseline = box.y + spec.pad_top + (box.height - spec.pad_top - spec.pad_bottom - line) / 2.0f + ascent;
            if (!spec.shown.empty())
                box.runs.push_back(TextRun { caption_x, baseline, spec.shown, &style, box.element, stack, measure(style, spec.shown) });
            float const status_x = box.x + button + 6.0f * (device_scale > 0 ? device_scale : 1.0f);
            float const room = box.x + box.width - status_x;
            std::u32string status = spec.status;
            if (!status.empty() && measure(style, status) > room) {
                while (!status.empty() && measure(style, status + U"\u2026") > room)
                    status.pop_back();
                status += U'\u2026';
            }
            if (!status.empty() && room > 0)
                box.runs.push_back(TextRun { status_x, baseline, status, &style, box.element, stack, measure(style, status) });
            control.button_width = button;
        } else {
            // A caption is centered in the room the padding leaves; a field's
            // text starts where the left padding ends.
            float const text_x = spec.centered
                ? box.x + spec.pad_left + (box.width - spec.pad_left - spec.pad_right - measure(style, spec.shown)) / 2.0f
                : box.x + inset_left + spec.pad_left;
            float const baseline = box.y + spec.pad_top + (box.height - spec.pad_top - spec.pad_bottom - line) / 2.0f + ascent;
            float const line_top = baseline - ascent;
            if (!spec.shown.empty()) {
                box.runs.push_back(TextRun { text_x, baseline, spec.shown, &style, box.element, stack,
                    measure(style, spec.shown) });
                box.runs.back().placeholder = spec.placeholder;
            }
            if (!spec.box.focused && is_text_kind(spec.box.kind) && !spec.placeholder) {
                if (spec.state && !spec.state->misspelled.empty())
                    add_misspelled(control, spec, 0, spec.shown.size(), stops_of(spec.shown, text_x), baseline);
                control.lines.push_back({ 0, spec.shown.size(), line_top, line_top + line, {} });
            }
            if (spec.box.focused && is_text_kind(spec.box.kind)) {
                std::vector<float> stops = stops_of(spec.shown, text_x);
                std::size_t const from = spec.shown_from;
                std::size_t const composing = spec.preedit_length;
                // Stops past the composing text are the value's.
                auto const stop_at = [&](std::size_t value_at) {
                    std::size_t at = value_at - std::min(value_at, from);
                    if (composing > 0 && at > spec.preedit_from)
                        at += composing;
                    return stops[std::min(at, stops.size() - 1)];
                };
                if (selecting && !spec.placeholder) {
                    std::size_t const a = std::max(sel_start, from);
                    std::size_t const b = std::min(sel_end, from + spec.shown.size() - composing);
                    if (a < b)
                        control.selected.push_back({ stop_at(a), stop_at(b), line_top, line_top + line });
                }
                if (spec.caret_visible)
                    control.focus_x = text_x + caret_x_at(spec.shown, spec.caret);
                if (spec.caret_visible && !selecting) {
                    control.caret_x = text_x + caret_x_at(spec.shown, spec.caret);
                    control.caret_top = line_top;
                    control.caret_bottom = line_top + line;
                }
                if (!spec.placeholder) {
                    if (composing > 0) {
                        // The value's stops alone: the composing text is
                        // between two of them.
                        std::vector<float> value_stops;
                        for (std::size_t i = 0; i < stops.size(); ++i) {
                            if (i <= spec.preedit_from || i > spec.preedit_from + composing)
                                value_stops.push_back(stops[i]);
                        }
                        stops = std::move(value_stops);
                    }
                    add_misspelled(control, spec, from, from + stops.size() - 1, stops, baseline);
                    control.lines.push_back({ from, from + stops.size() - 1, line_top, line_top + line, std::move(stops) });
                }
            }
            if (spec.preedit_length > 0) {
                std::u32string_view const shown(spec.shown);
                control.preedit_span = std::pair<float, float> {
                    text_x + caret_x_at(shown, spec.preedit_from),
                    text_x + caret_x_at(shown, spec.preedit_from + spec.preedit_length)
                };
            }
        }
        box.control = control;
    }

    // --- Inline layout: line building ----------------------------------------

    // What a line broken at a soft hyphen ends with: `hyphenate-character`,
    // or the hyphen U+2010 where the first available font draws one and the
    // hyphen-minus where it does not.
    std::u32string hyphen_text(ComputedStyle const& style) const
    {
        if (style.hyphenate_character)
            return decode_utf8(*style.hyphenate_character);
        return fonts_for(style).primary().glyph_index(0x2010) != 0 ? U"\x2010" : U"-";
    }

    // The used line-height: as written, or for `normal` what the primary
    // face asks for — its ascent, descent and line gap at this size (Ahem's
    // is exactly one em; a typical text face's a little over).
    // Whether an inline-level box moves itself or what is in it off the
    // baseline of the box around it (see mark_aligned).
    bool moves_content(ComputedStyle const& style) const
    {
        return !style.vertical_align.on_baseline() || style.dominant_baseline != css::BaselineMetric::Baseline
            || fonts_for(style).primary().metrics(style.font_size).alphabetic != 0;
    }

    // The two edges text-box-trim trims a block's lines to (css-inline-3
    // §5.2, §6.3): how far above and below the baseline of the block's own
    // text they lie. text-box-edge's `auto` is what line-fit-edge says, and
    // its `leading` the text edges. On a line whose baseline is the central
    // one both are measured from there.
    struct TextBoxEdges {
        float over;
        float under;
    };
    TextBoxEdges text_box_edges(ComputedStyle const& style, bool central) const
    {
        css::TextEdge edge = style.text_box_edge;
        if (edge.automatic)
            edge = style.line_fit_edge;
        if (edge.automatic)
            edge = css::TextEdge { false, css::TextEdgeOver::Text, css::TextEdgeUnder::Text };
        text::FaceMetrics const metrics = fonts_for(style).primary().metrics(style.font_size);
        TextBoxEdges edges { metrics.ascent, metrics.descent };
        switch (edge.over) {
        case css::TextEdgeOver::Text:
            break;
        case css::TextEdgeOver::Cap:
            edges.over = metrics.cap_height > 0 ? metrics.cap_height : metrics.ascent;
            break;
        case css::TextEdgeOver::Ex:
            edges.over = metrics.x_height > 0 ? metrics.x_height : style.font_size / 2.0f;
            break;
        case css::TextEdgeOver::Ideographic:
            edges.over = metrics.ideographic_over;
            break;
        case css::TextEdgeOver::IdeographicInk:
            edges.over = metrics.ideographic_face_over;
            break;
        }
        switch (edge.under) {
        case css::TextEdgeUnder::Text:
            break;
        case css::TextEdgeUnder::Alphabetic:
            edges.under = -metrics.alphabetic;
            break;
        case css::TextEdgeUnder::Ideographic:
            edges.under = -metrics.ideographic_under;
            break;
        case css::TextEdgeUnder::IdeographicInk:
            edges.under = -metrics.ideographic_face_under;
            break;
        }
        if (central) {
            edges.over -= metrics.central;
            edges.under += metrics.central;
        }
        return edges;
    }

    float line_height_of(ComputedStyle const& style) const
    {
        if (style.line_height.kind != css::LineHeight::Kind::Normal)
            return style.line_height_px();
        text::FaceMetrics const metrics = fonts_for(style).primary().metrics(style.font_size);
        return metrics.ascent + metrics.descent + metrics.line_gap;
    }

    float ascent_in_line(ComputedStyle const& style) const
    {
        // The half-leading model: the face's ascent, plus half of what the
        // line-height adds beyond the face's own height.
        text::FaceMetrics const metrics = fonts_for(style).primary().metrics(style.font_size);
        float const leading = line_height_of(style) - (metrics.ascent + metrics.descent);
        return metrics.ascent + leading / 2.0f;
    }

    // Lays the items into lines beside the context's floats; returns the
    // total height used. Floats met among the items are placed as they
    // come, and their boxes join `out`.
    // `opens_block` says these items start the block's own first formatted
    // line, which is the only line text-indent moves: a block whose content
    // is broken into several anonymous runs indents the first of them alone.
    // What an inline item spells out to the bidirectional algorithm. Text
    // is itself; an atomic box — a picture, a control, an inline-block — is
    // one object replacement character, which is neutral and so reads as
    // the text around it; an inline box that opens a level spells the
    // formatting character `unicode-bidi` asks for and closes it with the
    // matching pop. The rest take no room in the text.
    static std::u32string bidi_text_of(InlineItem const& item)
    {
        switch (item.kind) {
        case InlineItem::Kind::Word:
        case InlineItem::Kind::Space:
            return item.text;
        case InlineItem::Kind::Image:
        case InlineItem::Kind::Control:
        case InlineItem::Kind::Block:
        case InlineItem::Kind::Table:
            return std::u32string(1, 0xFFFC); // OBJECT REPLACEMENT CHARACTER
        case InlineItem::Kind::BoxStart:
        case InlineItem::Kind::BoxEnd: {
            bool const opening = item.kind == InlineItem::Kind::BoxStart;
            bool const rtl = item.style->direction == css::Direction::Rtl;
            switch (item.style->unicode_bidi) {
            case css::UnicodeBidi::Normal:
                return {};
            case css::UnicodeBidi::Embed:
                return std::u32string(1, opening ? (rtl ? 0x202B : 0x202A) : 0x202C);
            case css::UnicodeBidi::BidiOverride:
                return std::u32string(1, opening ? (rtl ? 0x202E : 0x202D) : 0x202C);
            case css::UnicodeBidi::Isolate:
                return std::u32string(1, opening ? (rtl ? 0x2067 : 0x2066) : 0x2069);
            case css::UnicodeBidi::IsolateOverride:
                // An isolate to the text around it, an override within
                // (css-writing-modes-3 §2.4.2).
                if (opening)
                    return rtl ? U"\x2067\x202E" : U"\x2066\x202D";
                return U"\x202C\x2069";
            case css::UnicodeBidi::Plaintext:
                // An isolate that takes the direction of its first strong
                // character, whatever `direction` says.
                return std::u32string(1, opening ? 0x2068 : 0x2069);
            }
            return {};
        }
        default:
            return {};
        }
    }

    // The bidirectional level of every inline item. A word whose characters
    // do not all share a level is cut where it changes, so every item that
    // comes back has one level and one only; `split` holds the items when
    // that happened and stays empty when it did not. Answers false when the
    // whole run sits at one even level — every line of an ordinary
    // left-to-right page — and then there is nothing to reorder.
    bool resolve_bidi(std::vector<InlineItem> const& items, ComputedStyle const& block_style,
        std::vector<InlineItem>& split, std::vector<std::uint8_t>& levels) const
    {
        bool const plaintext = block_style.unicode_bidi == css::UnicodeBidi::Plaintext;
        bool const overrides = block_style.unicode_bidi == css::UnicodeBidi::BidiOverride
            || block_style.unicode_bidi == css::UnicodeBidi::IsolateOverride;
        std::uint8_t const block_level = block_style.direction == css::Direction::Rtl ? 1 : 0;
        levels.assign(items.size(), block_level);
        std::vector<std::vector<std::uint8_t>> per_character(items.size());
        bool mixed = block_level != 0;

        auto const resolve_paragraph = [&](std::size_t first, std::size_t last) {
            std::u32string text;
            std::vector<std::size_t> owner; // character index -> item index
            for (std::size_t i = first; i < last; ++i) {
                for (char32_t const code_point : bidi_text_of(items[i])) {
                    text.push_back(code_point);
                    owner.push_back(i);
                }
            }
            if (text.empty())
                return;
            std::uint8_t const base = plaintext ? (first_strong_is_rtl(text) ? 1 : 0) : block_level;
            // An override on the block holds all its inline content to the
            // block's direction (css-writing-modes-3 §2.4.2): the paragraph
            // reads as if it opened with the override's control.
            std::size_t const lead = overrides ? 1 : 0;
            if (overrides)
                text.insert(text.begin(), block_level == 1 ? char32_t { 0x202E } : char32_t { 0x202D });
            BidiParagraph const resolved = bidi_resolve(text, base);
            // A boundary neutral rule X9 removed (a joiner, a soft hyphen,
            // not a bidi control, whose level places its box) takes the
            // level of the character before it, or after it at the start,
            // so it never cuts a run in two (UAX #9 §5.2): a zero width
            // joiner inside a word stays in the word.
            auto const level_at = [&](std::size_t c) {
                if (c >= resolved.removed.size() || !resolved.removed[c] || is_bidi_control(text[c]))
                    return resolved.levels[c];
                for (std::size_t k = c; k-- > lead;) {
                    if (!resolved.removed[k])
                        return resolved.levels[k];
                }
                for (std::size_t k = c + 1; k < text.size(); ++k) {
                    if (!resolved.removed[k])
                        return resolved.levels[k];
                }
                return resolved.levels[c];
            };
            for (std::size_t c = lead; c < text.size(); ++c) {
                std::uint8_t const level = level_at(c);
                per_character[owner[c - lead]].push_back(level);
                mixed = mixed || level != block_level;
            }
        };
        std::size_t paragraph_first = 0;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (items[i].kind != InlineItem::Kind::HardBreak)
                continue;
            resolve_paragraph(paragraph_first, i);
            paragraph_first = i + 1;
        }
        resolve_paragraph(paragraph_first, items.size());

        // Every item takes the level of its first character. One that spelled
        // nothing — an inline box under `unicode-bidi: normal`, which opens
        // no level of its own — is invisible to the algorithm and belongs to
        // the run beside it: where it opens, that is the run it opens onto;
        // where it closes, the run it closes off. Giving it the paragraph's
        // level instead would cut the run in two and reverse the halves.
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (!per_character[i].empty()) {
                levels[i] = per_character[i].front();
                continue;
            }
            bool const opening = items[i].kind != InlineItem::Kind::BoxEnd;
            std::optional<std::uint8_t> beside;
            if (opening) {
                for (std::size_t k = i + 1; k < items.size() && !beside; ++k) {
                    if (!per_character[k].empty())
                        beside = per_character[k].front();
                }
            }
            for (std::size_t k = i; k-- > 0 && !beside;) {
                if (!per_character[k].empty())
                    beside = per_character[k].back();
            }
            if (!beside) {
                for (std::size_t k = i + 1; k < items.size() && !beside; ++k) {
                    if (!per_character[k].empty())
                        beside = per_character[k].front();
                }
            }
            levels[i] = beside.value_or(block_level);
        }
        if (!mixed) {
            levels.clear();
            return false;
        }

        bool needs_split = false;
        for (std::size_t i = 0; i < items.size() && !needs_split; ++i) {
            for (std::uint8_t const level : per_character[i])
                needs_split = needs_split || level != per_character[i].front();
        }
        if (!needs_split)
            return true;

        std::vector<std::uint8_t> split_levels;
        for (std::size_t i = 0; i < items.size(); ++i) {
            std::vector<std::uint8_t> const& marks = per_character[i];
            bool const splittable = items[i].kind == InlineItem::Kind::Word
                || items[i].kind == InlineItem::Kind::Space;
            bool uniform = true;
            for (std::uint8_t const level : marks)
                uniform = uniform && level == marks.front();
            // A run of text spells one character per character, so a mark
            // per character is what makes the cut positions meaningful.
            if (!splittable || uniform || marks.size() != items[i].text.size()) {
                split.push_back(items[i]);
                split_levels.push_back(levels[i]);
                continue;
            }
            std::size_t from = 0;
            while (from < marks.size()) {
                std::size_t to = from;
                while (to < marks.size() && marks[to] == marks[from])
                    ++to;
                InlineItem piece = items[i];
                piece.text = items[i].text.substr(from, to - from);
                piece.source_from = items[i].source_from + static_cast<std::uint32_t>(from);
                split.push_back(std::move(piece));
                split_levels.push_back(marks[from]);
                from = to;
            }
        }
        levels = std::move(split_levels);
        return true;
    }

    // text-wrap: balance (css-text-4 §6.4.2): the narrowest the lines may be
    // and still be as few as in the whole width, found by halving. Text
    // alone is balanced, beside no float, up to as many lines as the
    // engines do; infinity leaves the lines as they break.
    float balanced_limit(std::vector<InlineItem> const& items, ComputedStyle const& block_style, float content_y, float content_x,
        float content_width, FloatContext const& floats, int list_depth, std::optional<float> containing_height, bool opens_block) const
    {
        constexpr std::size_t most_lines = 10;
        float const none = std::numeric_limits<float>::infinity();
        if (block_style.white_space == WhiteSpace::NoWrap || block_style.white_space == WhiteSpace::Pre || !(content_width > 1)
            || content_width > 1.0e6f)
            return none;
        for (InlineItem const& item : items) {
            if (item.kind != InlineItem::Kind::Word && item.kind != InlineItem::Kind::Space && item.kind != InlineItem::Kind::HardBreak
                && item.kind != InlineItem::Kind::BoxStart && item.kind != InlineItem::Kind::BoxEnd)
                return none;
        }
        // The trials count no lines toward the clamps around the block.
        struct KeptClamps {
            std::vector<LineClamp>& clamps;
            std::vector<LineClamp> value;
            ~KeptClamps() { clamps = std::move(value); }
        };
        KeptClamps const kept_clamps { line_clamps, std::exchange(line_clamps, {}) };
        bool const clamped = !kept_clamps.value.empty() && !kept_clamps.value.back().barrier;
        auto const lines_within = [&](float limit) {
            Box scratch;
            FloatContext scratch_floats;
            float const height = layout_lines(items, block_style, 0, 0, content_width, scratch, scratch_floats, list_depth, containing_height, opens_block, limit);
            return std::pair { scratch.lines.size(), height };
        };
        // A limit no line reaches: finite, so that the trial does not balance.
        auto const [count, height] = lines_within(content_width + 1);
        // Lines a clamp cuts off are not there to be balanced with.
        if (count < 2 || count > most_lines || (clamped && count > static_cast<std::size_t>(std::max(0, kept_clamps.value.back().remaining))))
            return none;
        FloatContext::Band const band = floats.line_band_over(content_y, content_y + height, content_x, content_x + content_width);
        if (band.right - band.left < content_width - 0.01f)
            return none;
        float enough = content_width;
        float short_of = 0;
        while (enough - short_of > 0.5f) {
            float const middle = (enough + short_of) / 2;
            (lines_within(middle).first <= count ? enough : short_of) = middle;
        }
        return enough;
    }

    float layout_lines(std::vector<InlineItem> const& source_items, ComputedStyle const& block_style,
        float content_x, float content_y, float content_width, Box& out,
        FloatContext& floats, int list_depth, std::optional<float> containing_height = std::nullopt,
        bool opens_block = true, float wrap_limit = std::numeric_limits<float>::infinity(),
        std::uint8_t trim = 0) const
    {
        if (block_style.text_wrap_style == css::TextWrapStyle::Balance && std::isinf(wrap_limit))
            wrap_limit = balanced_limit(source_items, block_style, content_y, content_x, content_width, floats, list_depth, containing_height, opens_block);
        ++t_census.lines;
        CensusTimer const timed(&t_census.lines_ms);
        // Which way each item reads, and so what order the entries of a
        // line are drawn in. With one even level throughout there is
        // nothing to reorder and the items are used exactly as they came.
        std::vector<InlineItem> split_items;
        std::vector<std::uint8_t> item_levels;
        bool const reorders = resolve_bidi(source_items, block_style, split_items, item_levels);
        std::vector<InlineItem> const& bidi_items = split_items.empty() ? source_items : split_items;
        // Where the lines may end: each item learns whether one may end in
        // front of it, and a word is cut at the opportunities inside it. A
        // block that never wraps has no use for any of it.
        bool const allow_wrap = block_style.white_space != WhiteSpace::NoWrap
            && block_style.white_space != WhiteSpace::Pre;
        std::vector<InlineItem> const wrapped_items
            = allow_wrap ? wrap_opportunities(bidi_items, item_levels) : std::vector<InlineItem>();
        std::vector<InlineItem> const& items = allow_wrap ? wrapped_items : bidi_items;

        struct Placed {
            Placed(std::u32string the_text, ComputedStyle const* the_style, bool space, float the_width,
                dom::Element const* the_element)
                : text(std::move(the_text))
                , style(the_style)
                , is_space(space)
                , width(the_width)
                , element(the_element)
            {
            }
            std::u32string text;
            ComputedStyle const* style;
            bool is_space;
            float width;
            dom::Element const* element;
            std::shared_ptr<Bitmap const> image; // an image item's picture (may be null)
            float image_density = 1; // its pixels per CSS px: what its own size is reckoned by
            float image_height = 0; // a picture's or a control's margin box height: its reach above the baseline
            bool is_image = false; // a picture or a control: an atomic box on the baseline
            std::optional<ControlSpec> control;
            // A control with a line of text in it — a field, a button, a
            // select — stands on the line by that text's baseline, as an
            // inline-block does by its last line's: how far below the top of
            // its margin box that is. A picture, a checkbox, a radio button
            // and a text area stand by their bottom edge, and have none.
            std::optional<float> text_baseline;
            // A picture's or a control's edges (a control's border and
            // padding are inside its own size, so only its margins count)
            // and the content box within them; `width` is the margin box.
            InlineEdges edges;
            float content_width = 0;
            float content_height = 0;
            // An inline-block: laid out at the origin, moved onto the line
            // at flush; its margin box reaches `ascent` above the baseline
            // and `descent` below it, and [since, until) names the
            // out-of-flow records made during its layout, moved with it.
            std::optional<Box> block;
            float ascent = 0;
            float descent = 0;
            // On a line whose baseline is the central one: how far the
            // central baseline of its last line lies below the margin box's
            // top; none synthesizes it at the middle of the margin box.
            std::optional<float> central_ascent;
            unsigned since = 0;
            unsigned until = 0;
            // The inline box this is aligned through (see
            // InlineItem::aligned); null sits on the baseline.
            std::shared_ptr<AlignNode> aligned;
            // Where an inline box opens or closes: the entry takes the room
            // that side's margin, border and padding ask for, draws nothing
            // itself, and does not save a space in front of it at the line's
            // end.
            bool box_edge = false;
            // Which of its box's two edges this is: the one the box opens with.
            bool edge_opens = false;
            // The bidirectional level the item this came from resolved to.
            // Rule L2 reads it to settle the order the line is drawn in.
            std::uint8_t level = 0;
            // The width of the spaces this text ends with, which hang past
            // a line's end rather than count toward its fit or alignment.
            float hang = 0;
            // The word ended with a soft hyphen that may hyphenate: a line
            // ending right after it ends with the hyphen, in its style.
            bool soft_hyphen = false;
            // Where the text came from (TextRun::source).
            dom::Node const* source = nullptr;
            std::uint32_t source_from = 0;
            // The text's glyphs as `width` was measured from them, with its
            // neighbors as context (TextRun::shaped); null to shape it when
            // the run is made.
            std::shared_ptr<text::ShapedText const> shaped;
        };

        // An inline box's run along one line: what to paint it as, and where
        // it starts and stops among the line's entries. A box broken over
        // several lines has one of these per line.
        struct BoxRun {
            ComputedStyle const* style;
            dom::Element const* element;
            std::size_t from; // the first entry inside it, or its opening edge
            std::size_t to; // one past the last entry, its closing edge included
            bool opened_here; // its left edge is on this line
            bool closed_here; // its right edge is on this line
            // How many inline boxes stood open around this one. A box that
            // makes a paint layer takes what is inside it along, and the
            // deeper of two has to be packed first so that it travels
            // inside the shallower rather than being left on the line.
            std::size_t depth;
            // Where the box stands in tree order among the boxes of this
            // content: the count of boxes opened before it. A box is
            // painted after the one it is inside (CSS 2.1 Appendix E), so
            // the fragments of a line are made in this order, not in the
            // order the boxes closed.
            std::ptrdiff_t order;
        };
        float y = content_y;
        // text-box-trim: whether the first line has given up its start, and
        // what the latest line would give up at its end.
        bool trimmed_start = false;
        std::optional<float> end_room;
        ComputedStyle const* first_line_root = nullptr; // the first line's own style, made when it is flushed
        // What was put beside the lines before the first was finished (the
        // floats it met, an initial letter) stands by where that line
        // starts, and what came after the last line by where that ends:
        // each moves with the edge when it is trimmed.
        std::size_t const children_at_start = out.children.size();
        std::size_t const floats_at_start = floats.floats.size();
        std::size_t children_after_line = out.children.size();
        std::size_t floats_after_line = floats.floats.size();
        // Where the latest line ends, and the floats a break after it put
        // the block's end below: clearance stands whatever the line gives up.
        float last_line_end = 0;
        css::Clear end_clear = css::Clear::None;
        std::vector<Placed> line;
        // The level of the item being read, stamped onto every entry it
        // leaves on the line — which is what `place` is for.
        std::uint8_t current_level = 0;
        auto const place = [&](Placed&& placed) {
            placed.level = current_level;
            line.push_back(std::move(placed));
        };
        float line_width = 0;
        // The inline-level out-of-flow boxes met while this line was being
        // filled. Each stands at a zero-width insertion point among the
        // line's entries, so where it ends up is only known once the line
        // is flushed: text-align places the content in the float band, and
        // justification stretches the spaces before the box along with the
        // rest. Each entry keeps the record's serial, how many entries
        // stand before the box, and the position the box was given when it
        // was recorded.
        struct LineAbsolute {
            unsigned serial = 0;
            std::size_t index = 0;
            float placed_at = 0;
        };
        std::vector<LineAbsolute> line_absolutes;
        // The block is the containing block for everything on its lines, so
        // its own direction — not the paragraph's, which the content can
        // settle for itself — is the one the relative offsets ask about.
        bool const block_rtl = block_style.direction == css::Direction::Rtl;
        // The room the current line has between floats, found where it starts.
        float line_left = content_x;
        float line_avail = content_width;
        // Whether that much does not fit the line. A box sized to its own
        // text gets the text's width back through sums and differences of
        // floats, a hair short now and then: what is over by less than the
        // layout unit of the engines that count in 1/64 px fits, as it does
        // in them.
        auto const past_line_end = [&](float extent) { return extent > std::min(line_avail, wrap_limit) + fit_slack; };
        // text-indent: how far the first line of this block starts in, and
        // nothing after it. A percentage is of the block's own content width.
        float const indent = opens_block ? resolve(block_style.text_indent, content_width) : 0.0f;
        bool first_line = true;
        // The inline boxes open where the line stands, outermost first, and
        // where each began on this line; a box still open when the line ends
        // starts the next one at its left edge.
        struct OpenBox {
            ComputedStyle const* style;
            dom::Element const* element;
            std::size_t from;
            bool opened_here;
            std::ptrdiff_t order;
        };
        std::vector<OpenBox> open_boxes;
        std::ptrdiff_t boxes_opened = 0;
        // Boxes that close here without having opened in these items
        // opened before all of them, the later to close the earlier.
        std::ptrdiff_t boxes_closed_unopened = 0;
        std::vector<BoxRun> box_runs; // finished on the line being built
        // Where the line being built could last have ended: the item a line
        // may end in front of, and what the line held — its entries, its
        // width, the box bookkeeping — when that item came up. When an item
        // that allows no line end in front of it does not fit, the line ends
        // here instead and the items since are read again onto the next
        // one: "foo<b>bar</b>" wraps as one word, not at its tag.
        struct Opportunity {
            std::size_t item;
            std::size_t entries;
            float width;
            std::vector<OpenBox> open_boxes;
            std::size_t box_runs;
            std::size_t absolutes;
        };
        std::optional<Opportunity> opportunity;
        // `unicode-bidi: plaintext` gives every paragraph the direction its
        // own first strongly directional character carries (UAX #9 P2/P3)
        // instead of the block's; a paragraph ends at a forced break. With
        // any other value every line reads the block's own direction. It is
        // settled here, before the first line is opened, because the indent
        // comes off the end the line starts at.
        bool const plaintext = block_style.unicode_bidi == css::UnicodeBidi::Plaintext;
        auto const paragraph_from = [&](std::size_t first) {
            std::u32string text;
            for (std::size_t i = first; i < items.size(); ++i) {
                if (items[i].kind == InlineItem::Kind::HardBreak)
                    break;
                if (items[i].kind == InlineItem::Kind::Word
                    || items[i].kind == InlineItem::Kind::Space)
                    text += items[i].text;
            }
            return first_strong_is_rtl(text);
        };
        bool paragraph_rtl
            = plaintext ? paragraph_from(0) : block_style.direction == css::Direction::Rtl;

        // (An initial letter takes the first line's indent with it.)
        bool indent_spent = false;
        auto const indent_now = [&] { return first_line && !indent_spent ? indent : 0.0f; };
        // The indent is taken off the end the line starts at, so it moves
        // the left edge in only when the line reads left to right; a
        // right-to-left line keeps its left edge and loses the room at its
        // own start, which is the right.
        auto const start_line = [&] {
            // Beside a shape the room changes down the line's own height:
            // the line is filled for the narrowest of it, as tall as the
            // block's lines are, so that it stands beside the shape and is
            // not sent below it for being filled too wide.
            FloatContext::Band const band = floats.shaped()
                ? floats.line_band_over(y, y + line_height_of(block_style), content_x, content_x + content_width)
                : floats.line_band_at(y, content_x, content_x + content_width);
            line_left = band.left + (paragraph_rtl ? 0.0f : indent_now());
            line_avail = std::max(0.0f, band.right - band.left - indent_now());
        };
        start_line();

        // An initial letter (css-inline-3 §7): the block's first letter made
        // `size` lines tall and sunk `sink` lines into the block, the lines
        // beside it kept clear of it as of a float. Its font size is found
        // from its font's cap height alone (§7.5.3): the capitals are as
        // tall as from the cap height of the first line it spans to the
        // baseline of the last, and its baseline is the baseline of the
        // line it sinks to (§7.6.1). Its own font-size, line-height and
        // vertical-align are not used (§7.5.1).
        auto const place_initial_letter = [&](std::u32string text, InlineItem const& item) {
            ComputedStyle const& asked = *item.style;
            css::InitialLetter const& letter = asked.initial_letter;
            float const sink = static_cast<float>(std::max(1, letter.sunk()));
            float const line_height = line_height_of(block_style);
            text::FaceMetrics const around = fonts_for(block_style).primary().metrics(block_style.font_size);
            float const cap_around = around.cap_height > 0 ? around.cap_height : around.ascent;
            float const cap_wanted = (letter.size - 1) * line_height + cap_around;
            text::FaceMetrics const per_em = fonts_for(asked).primary().metrics(1000.0f);
            float const cap_per_em = (per_em.cap_height > 0 ? per_em.cap_height : per_em.ascent) / 1000.0f;
            std::shared_ptr<ComputedStyle> const sized = owned_copy(asked);
            sized->font_size = cap_per_em > 0 ? cap_wanted / cap_per_em : asked.font_size;
            sized->line_height = css::LineHeight {};
            sized->vertical_align = css::VerticalAlign {};
            float const width = measure(*sized, text);
            // How far the letter's ink reaches below its baseline: the
            // lines it reaches are kept clear of it too (§7.5.5).
            float ink_below = 0;
            text::FontStack const& stack = fonts_for(*sized);
            for (char32_t const code_point : text) {
                text::FontStack::Glyph const glyph = stack.glyph_for(code_point);
                text::Face::Coverage const ink = glyph.face->coverage(glyph.glyph, sized->font_size, false, false);
                if (ink.width > 0 && ink.height > 0)
                    ink_below = std::max(ink_below, static_cast<float>(ink.top + ink.height) - ink.rise);
            }
            float const margin_top = resolve(asked.margin_top, content_width);
            float const margin_bottom = resolve(asked.margin_bottom, content_width);
            float const start_edge = asked.border_left.width + resolve(asked.padding_left, content_width);
            float const end_edge = asked.border_right.width + resolve(asked.padding_right, content_width);
            float const over_edge = asked.border_top.width + resolve(asked.padding_top, content_width);
            float const under_edge = asked.border_bottom.width + resolve(asked.padding_bottom, content_width);
            // A letter that stands above the line it starts on (a raised or
            // sunken one) moves that line down by the lines it stands
            // above; and the line starts below an earlier initial letter.
            for (FloatBox const& box : floats.floats) {
                if (box.initial_letter)
                    y = std::max(y, box.bottom);
            }
            // (A first line trimmed at its start gives that room up too: the
            // letter then stands above the block's edge.)
            float const top = y;
            if (!(trim & 1))
                y += std::max(0.0f, std::ceil(letter.size) - sink) * line_height;
            float baseline = y + ascent_in_line(block_style) + (sink - 1) * line_height + margin_top;
            float box_top = baseline - cap_wanted;
            float box_height = cap_wanted + ink_below;
            // Down a page of upright or mixed text the lines are set on
            // their central baselines: the letter's own central baseline
            // stands midway between those of the first and the last line it
            // spans, and its box is its em box. Where the lines' over side
            // faces the block end its ascenders face that way too.
            if ((frame_mode == css::WritingMode::VerticalRl || frame_mode == css::WritingMode::VerticalLr)
                && block_style.text_orientation != css::TextOrientation::Sideways) {
                text::FaceMetrics const own = stack.primary().metrics(sized->font_size);
                float const center = y + line_height / 2.0f + (sink - 1 - (letter.size - 1) / 2.0f) * line_height + margin_top;
                baseline = line_over_at_block_start(frame_mode) ? center + own.central : center - own.central;
                box_top = center - (own.ascent + own.descent) / 2.0f;
                box_height = own.ascent + own.descent;
            }
            FloatContext::Band const band = floats.band_at(top, content_x, content_x + content_width);
            // The first line's indent goes before the letter, and before
            // the letter's own content once more, as the shipping engine
            // that sets initial letters has it.
            float const lead = 2 * indent;
            float const outer = lead + resolve(asked.margin_left, content_width) + start_edge + width + end_edge
                + resolve(asked.margin_right, content_width);
            float const outer_left = block_rtl ? band.right - outer : band.left;
            float const glyph_x = block_rtl ? outer_left + resolve(asked.margin_left, content_width) + start_edge
                                            : outer_left + lead + resolve(asked.margin_left, content_width) + start_edge;
            Box box;
            box.element = item.element;
            box.style = sized.get();
            box.x = glyph_x - start_edge;
            box.y = box_top - over_edge;
            box.width = start_edge + width + end_edge;
            box.height = over_edge + box_height + under_edge;
            box.floating = true;
            box.runs.push_back(TextRun { glyph_x, baseline, std::move(text), sized.get(), item.element, &stack, width, frame_mode });
            box.runs.back().source = item.source;
            box.runs.back().source_from = item.source_from;
            FloatBox excluded { outer_left, outer_left + outer, std::min(top, box.y - margin_top),
                box.y + box.height + margin_bottom, !block_rtl };
            excluded.initial_letter = true;
            floats.floats.push_back(std::move(excluded));
            out.children.push_back(std::move(box));
            indent_spent = true;
        };
        // A float met mid-line that does not fit beside what the line holds
        // goes under the line, once the line is complete: the line itself
        // runs on as if the float were not there.
        std::vector<InlineItem const*> pending_floats;
        auto const place_pending = [&] {
            if (pending_floats.empty())
                return;
            for (InlineItem const* pending : pending_floats) {
                place_float(*pending->element, *pending->style, content_x, content_x + content_width, y,
                    list_depth, floats, out, block_rtl, containing_height);
            }
            pending_floats.clear();
            start_line();
        };

        // `last_line` is set where the line ends the block or ends at a
        // forced break: those keep their start alignment under
        // text-align: justify (CSS 2.1 §16.2), the rest are stretched.
        auto const flush_line = [&](bool last_line = false) {
            opportunity.reset(); // the next line has no past to back up into yet
            // What this line adds, so that a frame whose ascenders face its
            // block end can turn the finished line over inside its own box.
            std::size_t const runs_before = out.runs.size();
            std::size_t const children_before = out.children.size();
            // A space at the end of a line is dropped, and an inline box
            // closing after it does not save it: the edges are stepped over
            // on the way back, and the entries they index shift with them.
            for (std::size_t i = line.size(); i-- > 0;) {
                if (line[i].box_edge)
                    continue;
                if (!line[i].is_space)
                    break;
                line_width -= line[i].width;
                line.erase(line.begin() + static_cast<std::ptrdiff_t>(i));
                for (BoxRun& run : box_runs) {
                    run.from -= run.from > i ? 1 : 0;
                    run.to -= run.to > i ? 1 : 0;
                }
                for (OpenBox& box : open_boxes)
                    box.from -= box.from > i ? 1 : 0;
                for (LineAbsolute& absolute : line_absolutes)
                    absolute.index -= absolute.index > i ? 1 : 0;
            }
            // What hangs past the line's end — a preserved space, an
            // ideographic space — is drawn but not measured for the fit or
            // the alignment: the last entry that is not an edge gives it
            // up. Before a forced break — a <br>, the end of the block —
            // pre-wrap's spaces hang only when they would overflow
            // (css-text-3 §4.1.3): when they fit they count, so that a
            // centred line keeps the symmetry its leading spaces gave it.
            float hung = 0;
            for (std::size_t i = line.size(); i-- > 0;) {
                if (line[i].box_edge)
                    continue;
                bool const conditional = last_line && line[i].style
                    && line[i].style->white_space == WhiteSpace::PreWrap;
                if (!(conditional && line_width <= line_avail + 0.01f))
                    hung = line[i].hang;
                break;
            }
            line_width -= hung;
            // The line box (CSS 2.1 §10.8): every box on the line reaches
            // some way above and below the baseline it is aligned to — the
            // strut of the block's own font, text by its ascent and descent
            // within its line height, a picture by its height, an
            // inline-block by its ascent and descent — raised or lowered by
            // its vertical-align; the line runs from the uppermost top to
            // the lowermost bottom. A box aligned top or bottom sits at the
            // line's edge once the rest is placed, and a taller one grows
            // the line.
            using Shift = css::VerticalAlign::Shift;
            using Metric = css::BaselineMetric;
            struct Extent {
                float above;
                float below;
            };
            // How far a picture reaches above the baseline it is set on: it
            // stands on that baseline across the page, its whole height
            // above it; down the page there is no such edge to stand on, so
            // it is set astride the line by its middle (css-writing-modes
            // §4.4) and a line holding one picture measures it and no more.
            auto const image_above = [&](float height) {
                return css::is_vertical(frame_mode) ? height / 2.0f : height;
            };
            // Down the page, with the glyphs of a horizontal script turned or
            // stood up, the line's dominant baseline is the central one
            // (css-writing-modes-4 §4.2): text reaches half its line height
            // each way from it, an inline-block sits on its last line's
            // central baseline (or astride it, with none), and each run
            // is drawn on its alphabetic baseline, which lies half of what
            // its ascent exceeds its descent by below the central one.
            // Sideways text keeps the alphabetic baseline.
            bool const central = (frame_mode == css::WritingMode::VerticalRl || frame_mode == css::WritingMode::VerticalLr)
                && block_style.text_orientation != css::TextOrientation::Sideways;
            // The line's own text — its root inline box — is the block's,
            // in the font ::first-line gives it on the first line
            // (css-pseudo-4 §2.3). Its line height stays the block's own:
            // ::first-line is an inline box inside the root one (CSS 2.1
            // §5.12.1), so a line-height written on it is its content's,
            // and the block's still holds the line open.
            if (first_line && block_style.first_line && !first_line_root) {
                if (block_style.first_line->line_height == block_style.line_height) {
                    first_line_root = block_style.first_line.get();
                } else {
                    std::shared_ptr<ComputedStyle> const copy = owned_copy(*block_style.first_line);
                    copy->line_height = block_style.line_height;
                    first_line_root = copy.get();
                }
            }
            ComputedStyle const& line_style = first_line && first_line_root ? *first_line_root : block_style;
            auto const alphabetic_below = [&](ComputedStyle const& of) {
                if (!central)
                    return 0.0f;
                return fonts_for(of).primary().metrics(of.font_size).central;
            };
            // What an inline box's own font and line height reach above and
            // below the baseline the line is set on (CSS 2.1 §10.8.1's
            // strut): the ascent and descent with half the leading each,
            // measured from the central baseline on a vertical line.
            auto const strut_of = [&](ComputedStyle const& of) -> Extent {
                float const ascent = ascent_in_line(of) - alphabetic_below(of);
                return { ascent, line_height_of(of) - ascent };
            };
            auto const atomic_above = [&](Placed const& placed) {
                if (placed.text_baseline && !css::is_vertical(frame_mode))
                    return std::min(*placed.text_baseline, placed.image_height);
                return image_above(placed.image_height);
            };
            auto const extent_of = [&](Placed const& placed) -> Extent {
                if (placed.block) {
                    if (central) {
                        float const height = placed.ascent + placed.descent;
                        float const over = placed.central_ascent.value_or(height / 2.0f);
                        return { over, height - over };
                    }
                    return { placed.ascent, placed.descent };
                }
                if (placed.is_image) {
                    float const above = atomic_above(placed);
                    return { above, placed.image_height - above };
                }
                Extent extent = strut_of(*placed.style);
                // Under line-height: normal, text drawn from a fallback face
                // reaches as far as that face's own metrics say (CSS 2.1
                // §10.8.1): the line grows to hold every face on it, the
                // primary's strut being in it already.
                if (placed.style->line_height.kind == css::LineHeight::Kind::Normal && !placed.text.empty()
                    && !placed.box_edge) {
                    text::FontStack const& stack = fonts_for(*placed.style);
                    text::Face const* seen = &stack.primary();
                    for (char32_t const c : placed.text) {
                        text::FontStack::Glyph const glyph = stack.glyph_for(c);
                        if (glyph.face == seen)
                            continue;
                        seen = glyph.face;
                        text::FaceMetrics const metrics = glyph.face->metrics(placed.style->font_size);
                        // From the central baseline a face reaches as much
                        // less above and more below as that baseline lies
                        // above its zero line.
                        float const lift = central ? metrics.central : 0.0f;
                        extent.above = std::max(extent.above, metrics.ascent - lift + metrics.line_gap / 2.0f);
                        extent.below = std::max(extent.below, metrics.descent + lift + metrics.line_gap / 2.0f);
                    }
                }
                return extent;
            };
            // Baseline alignment (css-inline-3 §4): each box is set by
            // matching one of its baselines to the same baseline of the box
            // around it, then moved by its baseline-shift; a box with a
            // line-relative shift (top, center, bottom) is set against the
            // line box instead, with everything aligned through it.
            // How far a baseline of a box's first available font lies above
            // the baseline the line is set on: the font's zero line, or the
            // central baseline on a vertical line.
            auto const metric_above = [&](ComputedStyle const& of, Metric metric) {
                text::FaceMetrics const m = fonts_for(of).primary().metrics(of.font_size);
                float const reference = central ? m.central : 0.0f;
                switch (metric) {
                case Metric::TextBottom:
                    return -m.descent - reference;
                case Metric::Ideographic:
                    return m.ideographic_under - reference;
                case Metric::Central:
                    return m.central - reference;
                case Metric::Mathematical:
                    return m.math - reference;
                case Metric::Hanging:
                    return m.hanging - reference;
                case Metric::TextTop:
                    return m.ascent - reference;
                case Metric::Baseline:
                case Metric::Alphabetic:
                case Metric::Middle:
                    break;
                }
                return m.alphabetic - reference;
            };
            // Half the x-height of a box's font above its baseline: where
            // `middle` puts the midpoint of a box aligned in it (CSS 2.1
            // §10.8.1, which every engine keeps to), the x-height its
            // face's own or else half an em.
            auto const x_middle = [&](ComputedStyle const& of) {
                text::FaceMetrics const m = fonts_for(of).primary().metrics(of.font_size);
                return (m.x_height > 0 ? m.x_height : of.font_size / 2.0f) / 2.0f;
            };
            // The baseline a box's content is aligned by unless it says
            // otherwise: its dominant-baseline, `auto` being the line's own.
            auto const dominant_of = [&](ComputedStyle const& of) {
                return of.dominant_baseline != Metric::Baseline ? of.dominant_baseline : central ? Metric::Central : Metric::Alphabetic;
            };
            auto const moved_by = [&](css::VerticalAlign const& align, ComputedStyle const& own, ComputedStyle const& around) {
                switch (align.shift) {
                case Shift::Sub:
                    return -around.font_size / 5.0f;
                case Shift::Super:
                    return around.font_size / 3.0f;
                case Shift::Length:
                    return resolve(align.offset, line_height_of(own));
                case Shift::Top:
                case Shift::Center:
                case Shift::Bottom:
                    break;
                }
                return 0.0f;
            };
            // How far an inline box's baseline is raised above that of the
            // box around it. text-top and text-bottom set the edges of the
            // box's own line height against the parent's text edges, and
            // middle its midpoint half the parent's x-height up, as CSS 2.1
            // has them; the other baselines are matched font to font.
            auto const box_raised = [&](ComputedStyle const& own, ComputedStyle const& around) {
                css::VerticalAlign const& align = own.vertical_align;
                Metric const metric = align.alignment == Metric::Baseline ? dominant_of(around) : align.alignment;
                Extent const extent = strut_of(own);
                float raised = 0;
                switch (metric) {
                case Metric::TextTop:
                    raised = metric_above(around, Metric::TextTop) - extent.above;
                    break;
                case Metric::TextBottom:
                    raised = metric_above(around, Metric::TextBottom) + extent.below;
                    break;
                case Metric::Middle:
                    raised = x_middle(around) - (extent.above - extent.below) / 2.0f;
                    break;
                default:
                    raised = metric_above(around, metric) - metric_above(own, metric);
                    break;
                }
                return raised + moved_by(align, own, around);
            };
            // The same of an atomic box, whose baselines other than the one
            // its content gives it are made from its margin box (appendix
            // A.3): the under edge, the middle, or the over edge.
            auto const atomic_raised = [&](css::VerticalAlign const& align, ComputedStyle const& own, ComputedStyle const& around,
                                           Extent const& extent) {
                Metric const metric = align.alignment == Metric::Baseline ? dominant_of(around) : align.alignment;
                float const middle = (extent.above - extent.below) / 2.0f;
                float raised = 0;
                switch (metric) {
                case Metric::TextTop:
                case Metric::Hanging:
                    raised = metric_above(around, metric) - extent.above;
                    break;
                case Metric::TextBottom:
                case Metric::Ideographic:
                    raised = metric_above(around, metric) + extent.below;
                    break;
                case Metric::Middle:
                    raised = x_middle(around) - middle;
                    break;
                case Metric::Mathematical:
                    raised = metric_above(around, metric) - middle;
                    break;
                case Metric::Central:
                    // On a vertical line the box is measured about its
                    // central baseline already.
                    raised = metric_above(around, metric) - (central ? 0.0f : middle);
                    break;
                case Metric::Baseline:
                case Metric::Alphabetic:
                    raised = metric_above(around, Metric::Alphabetic) + (central ? extent.below : 0.0f);
                    break;
                }
                return raised + moved_by(align, own, around);
            };
            // Where a box stands: how far its baseline is raised above the
            // line's — or, inside a box with a line-relative shift, above
            // that box's (`group`).
            struct Standing {
                float raised = 0;
                AlignNode const* group = nullptr;
            };
            std::vector<std::pair<AlignNode const*, Standing>> standings;
            auto const standing_of = [&](auto const& self, AlignNode const* node) -> Standing {
                if (!node)
                    return {};
                for (auto const& [known, standing] : standings) {
                    if (known == node)
                        return standing;
                }
                Standing standing;
                if (node->style->vertical_align.line_relative()) {
                    standing.group = node;
                } else {
                    standing = self(self, node->parent.get());
                    standing.raised += box_raised(*node->style, node->parent ? *node->parent->style : line_style);
                }
                standings.emplace_back(node, standing);
                return standing;
            };
            auto const entry_standing = [&](Placed const& placed) -> Standing {
                if (!placed.block && !placed.is_image)
                    return standing_of(standing_of, placed.aligned.get());
                // An atomic box: its own alignment where it has one, in the
                // box around it.
                AlignNode const* const own = placed.aligned && placed.aligned->atomic ? placed.aligned.get() : nullptr;
                AlignNode const* const around = own ? own->parent.get() : placed.aligned.get();
                static constexpr css::VerticalAlign on_baseline {};
                css::VerticalAlign const& align = own ? own->style->vertical_align : on_baseline;
                if (own && align.line_relative())
                    return { 0, own };
                Standing standing = standing_of(standing_of, around);
                standing.raised += atomic_raised(align, *placed.style, around ? *around->style : line_style, extent_of(placed));
                return standing;
            };
            float above = strut_of(line_style).above;
            float below = strut_of(line_style).below;
            // What is aligned through each box with a line-relative shift:
            // how far it reaches above and below that box's baseline.
            struct Group {
                AlignNode const* node;
                float above;
                float below;
            };
            std::vector<Group> groups;
            auto const group_of = [&](AlignNode const* node) -> Group& {
                for (Group& group : groups) {
                    if (group.node == node)
                        return group;
                }
                groups.push_back(Group { node, -std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity() });
                return groups.back();
            };
            std::vector<Standing> stands(line.size());
            for (std::size_t i = 0; i < line.size(); ++i) {
                stands[i] = entry_standing(line[i]);
                Extent const extent = extent_of(line[i]);
                if (stands[i].group) {
                    Group& group = group_of(stands[i].group);
                    group.above = std::max(group.above, extent.above + stands[i].raised);
                    group.below = std::max(group.below, extent.below - stands[i].raised);
                    continue;
                }
                above = std::max(above, extent.above + stands[i].raised);
                below = std::max(below, extent.below - stands[i].raised);
            }
            float line_top = 0; // both relative to the top the baseline boxes set
            float line_bottom = above + below;
            for (Group const& group : groups) {
                if (group.node->style->vertical_align.shift == Shift::Top)
                    line_bottom = std::max(line_bottom, group.above + group.below);
            }
            for (Group const& group : groups) {
                if (group.node->style->vertical_align.shift == Shift::Bottom)
                    line_top = std::min(line_top, line_bottom - (group.above + group.below));
            }
            for (Group const& group : groups) {
                // A centered subtree taller than the line grows it evenly.
                float const over = group.above + group.below - (line_bottom - line_top);
                if (group.node->style->vertical_align.shift == Shift::Center && over > 0) {
                    line_top -= over / 2.0f;
                    line_bottom += over / 2.0f;
                }
            }
            float const line_height = line_bottom - line_top;
            // The line must not overlap a float anywhere along its height
            // (CSS 2.1 §9.5): where a float starting lower narrows it, the
            // line takes the narrower room when its content fits, else it
            // moves below the next float and reads its room again.
            for (int round = 0; round < (floats.shaped() ? 4096 : 16); ++round) {
                FloatContext::Band const over
                    = floats.line_band_over(y, y + line_height, content_x, content_x + content_width);
                float const room = std::max(0.0f, over.right - over.left);
                // Room enough, or as much as there is anywhere: a line too long
                // for any room goes where no float narrows it.
                if (room >= line_avail - 0.01f && over.left <= line_left + 0.01f
                    && (!floats.shaped() || line_width <= line_avail + 0.01f || room >= content_width - indent_now() - 0.01f))
                    break;
                std::optional<float> const next = floats.next_line_place(y);
                if (line_width <= room || line.empty() || !next || *next <= y) {
                    line_left = over.left + (paragraph_rtl ? 0.0f : indent_now());
                    line_avail = std::max(0.0f, room - indent_now());
                    break;
                }
                y = *next;
                start_line();
            }
            // text-box-trim (css-inline-3 §6.2): the first line gives up
            // what lies between its block-start edge and the edge of the
            // block's own text that faces it, and the last line the same at
            // its block-end edge, which is taken off the height once every
            // line is in. Where the lines' over side is the block end
            // (vertical-lr) the block-start edge is the line's under side.
            if (trim) {
                TextBoxEdges const edges = text_box_edges(line_style, central);
                float const over_room = above - line_top - edges.over;
                float const under_room = line_bottom - above - edges.under;
                bool const over_first = line_over_at_block_start(frame_mode);
                if ((trim & 1) && !trimmed_start) {
                    trimmed_start = true;
                    float const given_up = over_first ? over_room : under_room;
                    y -= given_up;
                    for (std::size_t c = children_at_start; c < out.children.size(); ++c)
                        out.children.links()[c].shift(0, -given_up);
                    for (std::size_t f = floats_at_start; f < floats.floats.size(); ++f) {
                        floats.floats[f].top -= given_up;
                        floats.floats[f].bottom -= given_up;
                    }
                }
                end_room = over_first ? under_room : over_room;
                last_line_end = y + line_height;
                end_clear = css::Clear::None;
            }
            float const baseline = y - line_top + above;
            auto const baseline_of = [&](Standing const& standing) {
                if (!standing.group)
                    return baseline - standing.raised;
                Group const& group = group_of(standing.group);
                switch (standing.group->style->vertical_align.shift) {
                case Shift::Top:
                    return y + group.above - standing.raised;
                case Shift::Bottom:
                    return y + line_height - group.below - standing.raised;
                default:
                    return y + (line_height - (group.above + group.below)) / 2.0f + group.above - standing.raised;
                }
            };
            // Which alignment this line takes (css-text-3 §7.2): the block's,
            // except that the last line — and any line ended by a forced
            // break — answers to text-align-last. Its `auto` starts a
            // justified block's last line at the start edge and otherwise
            // leaves the block's own alignment alone, which is why
            // `text-align: justify-all` exists to ask for the other thing.
            // `start` and `end` are sides only once the block says which way
            // its content runs (css-writing-modes-4 §2.1).
            css::TextAlign const start_side
                = paragraph_rtl ? css::TextAlign::Right : css::TextAlign::Left;
            css::TextAlign const end_side
                = paragraph_rtl ? css::TextAlign::Left : css::TextAlign::Right;
            auto const sided = [&](css::TextAlign written) {
                if (written == css::TextAlign::Start || written == css::TextAlign::MatchParent)
                    return start_side; // match-parent was settled while the style was computed
                return written == css::TextAlign::End ? end_side : written;
            };
            css::TextAlign align = sided(block_style.text_align);
            if (last_line) {
                switch (block_style.text_align_last) {
                case css::TextAlignLast::Auto:
                    if (align == css::TextAlign::Justify)
                        align = start_side;
                    break;
                case css::TextAlignLast::Start:
                case css::TextAlignLast::MatchParent:
                    align = start_side;
                    break;
                case css::TextAlignLast::End:
                    align = end_side;
                    break;
                case css::TextAlignLast::Left:
                    align = css::TextAlign::Left;
                    break;
                case css::TextAlignLast::Right:
                    align = css::TextAlign::Right;
                    break;
                case css::TextAlignLast::Center:
                    align = css::TextAlign::Center;
                    break;
                case css::TextAlignLast::Justify:
                    align = css::TextAlign::Justify;
                    break;
                }
            }
            // text-align: justify (CSS 2.1 §16.2): the room the line did not
            // use is shared out among the spaces between its words, so both
            // its edges come out flush. Only the spaces stretch — the words
            // keep the widths their font gave them — and a line with none of
            // them (one long word, or a row of pictures) stays where it is.
            // A space is one entry of its own here, which is what makes this
            // a single pass; text kept whole by `white-space: pre-wrap` holds
            // its spaces inside a word and so has nothing to stretch yet.
            if (align == css::TextAlign::Justify && line_avail > line_width
                && block_style.text_justify != css::TextJustify::None) {
                std::size_t spaces = 0;
                for (Placed const& placed : line)
                    spaces += placed.is_space ? 1 : 0;
                if (spaces > 0) {
                    float const share = (line_avail - line_width) / static_cast<float>(spaces);
                    for (Placed& placed : line) {
                        if (!placed.is_space)
                            continue;
                        placed.width += share;
                        line_width += share;
                    }
                }
            }
            float x = line_left;
            // A line whose contents are too long for it is start-aligned,
            // whatever text-align says, and what does not fit overflows its
            // end edge (css-text-3 §7.1): a picture three boxes wide in a
            // centred cell begins at the cell's start, not a box before it.
            if (line_width > line_avail) {
                if (block_rtl)
                    x += line_avail - line_width;
            } else if (align == css::TextAlign::Center) {
                x += (line_avail - line_width) / 2.0f;
            } else if (align == css::TextAlign::Right) {
                x += line_avail - line_width;
            }
            // A right-to-left line is drawn from its end, so what hangs past
            // that end comes first: it starts that much further left, and
            // the rest lands where the alignment put it.
            if (paragraph_rtl)
                x -= hung;
            // Where each inline-level box out of the flow would have begun,
            // now that the line's content has been placed (css-position-3
            // §3.5.2). Its hypothetical box takes no room, so its
            // inline-start edge meets the point the entries before it reach
            // — measured from the line's start, which is its right-hand end
            // in a right-to-left paragraph. Recorded before text-align
            // moved the line and before justification stretched it, so the
            // difference is applied to the record now.
            for (LineAbsolute const& absolute : line_absolutes) {
                float before = 0;
                for (std::size_t i = 0; i < absolute.index && i < line.size(); ++i)
                    before += line[i].width;
                float const at = paragraph_rtl ? x + line_width - before : x + before;
                shift_recorded(absolute.serial, absolute.serial + 1, at - absolute.placed_at, 0);
            }
            line_absolutes.clear();
            // Rule L2: the order the entries are drawn in. From the deepest
            // level down to the shallowest odd one, every stretch at or
            // above that level is reversed — which, with one even level
            // throughout, reverses nothing and leaves the line exactly as it
            // was collected.
            std::vector<std::size_t> visual(line.size());
            for (std::size_t i = 0; i < line.size(); ++i)
                visual[i] = i;
            if (reorders && !line.empty()) {
                std::uint8_t highest = 0;
                std::uint8_t lowest_odd = 0xFF;
                for (Placed const& placed : line) {
                    highest = std::max(highest, placed.level);
                    if (placed.level & 1)
                        lowest_odd = std::min(lowest_odd, placed.level);
                }
                for (std::uint8_t level = highest; level >= lowest_odd && level > 0; --level) {
                    for (std::size_t k = 0; k < visual.size(); ++k) {
                        if (line[visual[k]].level < level)
                            continue;
                        std::size_t end = k;
                        while (end < visual.size() && line[visual[end]].level >= level)
                            ++end;
                        std::reverse(visual.begin() + static_cast<std::ptrdiff_t>(k),
                            visual.begin() + static_cast<std::ptrdiff_t>(end));
                        k = end;
                    }
                }
            }
            // CSS 2.1 §8.6: an inline box's margin, border and padding are
            // drawn in visual order — its opening side at the end its own
            // direction starts from, its closing side at the other — wherever
            // the reordering left the entries they came in. Innermost first,
            // so a box's edges also hold the edges of the boxes inside it.
            if (std::any_of(line.begin(), line.end(), [](Placed const& placed) { return placed.box_edge; })) {
                struct EdgedBox {
                    std::size_t from;
                    std::size_t to;
                    ComputedStyle const* style;
                    std::size_t depth;
                };
                std::vector<EdgedBox> edged;
                for (BoxRun const& run : box_runs)
                    edged.push_back({ run.from, run.to, run.style, run.depth });
                for (std::size_t d = 0; d < open_boxes.size(); ++d)
                    edged.push_back({ open_boxes[d].from, line.size(), open_boxes[d].style, d });
                std::stable_sort(edged.begin(), edged.end(),
                    [](EdgedBox const& a, EdgedBox const& b) { return a.depth > b.depth; });
                for (EdgedBox const& box : edged) {
                    std::size_t const from = std::min(box.from, line.size());
                    std::size_t const to = std::min(box.to, line.size());
                    if (from >= to)
                        continue;
                    std::optional<std::size_t> opens;
                    std::optional<std::size_t> closes;
                    if (line[from].box_edge && line[from].edge_opens && line[from].style == box.style)
                        opens = from;
                    if (line[to - 1].box_edge && !line[to - 1].edge_opens && line[to - 1].style == box.style)
                        closes = to - 1;
                    if (!opens && !closes)
                        continue;
                    std::size_t anchor = visual.size();
                    for (std::size_t k = 0; k < visual.size(); ++k) {
                        if (visual[k] == opens || visual[k] == closes)
                            anchor = std::min(anchor, k);
                    }
                    std::erase_if(visual, [&](std::size_t entry) { return entry == opens || entry == closes; });
                    anchor = std::min(anchor, visual.size());
                    std::optional<std::size_t> low;
                    std::optional<std::size_t> high;
                    for (std::size_t k = 0; k < visual.size(); ++k) {
                        if (visual[k] < from || visual[k] >= to)
                            continue;
                        if (!low)
                            low = k;
                        high = k;
                    }
                    bool const rtl_box = box.style->direction == css::Direction::Rtl;
                    std::optional<std::size_t> const left_side = rtl_box ? closes : opens;
                    std::optional<std::size_t> const right_side = rtl_box ? opens : closes;
                    std::size_t const before = low.value_or(anchor);
                    std::size_t const after = high ? *high + 1 : anchor;
                    // The later position first, so the earlier one stands.
                    if (right_side)
                        visual.insert(visual.begin() + static_cast<std::ptrdiff_t>(after), *right_side);
                    if (left_side)
                        visual.insert(visual.begin() + static_cast<std::ptrdiff_t>(before), *left_side);
                }
            }
            // Where each entry begins and ends once it is placed, so the
            // inline boxes around them can be drawn — they are no longer in
            // the order the entries were collected, so a box takes the room
            // between the leftmost and rightmost of the entries inside it.
            float const line_end = x + line_width;
            std::vector<float> entry_left(line.size() + 1, x);
            std::vector<float> entry_right(line.size() + 1, x);
            entry_left[line.size()] = line_end;
            entry_right[line.size()] = line_end;
            // And what each entry left behind, so a relatively positioned
            // inline box can take its content with it (§9.4.3).
            std::vector<std::size_t> run_from(line.size() + 1, out.runs.size());
            std::vector<std::size_t> run_to(line.size() + 1, out.runs.size());
            std::vector<std::size_t> child_from(line.size() + 1, out.children.size());
            std::vector<std::size_t> child_to(line.size() + 1, out.children.size());
            for (std::size_t const i : visual) {
                run_from[i] = out.runs.size();
                child_from[i] = out.children.size();
                Placed& placed = line[i];
                float const width = placed.width;
                // Where this box's own baseline lands: the line's, raised by
                // its shift; with a line-relative shift, the top of what is
                // aligned through that box at the line's top, its bottom at
                // the line's bottom, or its middle at the line's.
                float const own_baseline = baseline_of(stands[i]);
                if (placed.block) {
                    // Laid out with its margin box's left edge and its
                    // border box's top at the origin: moved so the margin
                    // box's top-left lands at (x, own baseline − ascent),
                    // with the static positions recorded inside it. Where
                    // the line is turned over when it is finished the box
                    // is moved rigidly, so the margin that ends up on its
                    // block-start side is the one set here at its end.
                    float const dx = x;
                    float const dy = own_baseline - extent_of(placed).above
                        + resolve(line_over_at_block_start(frame_mode) ? placed.style->margin_top
                                                                       : placed.style->margin_bottom,
                            content_width);
                    shift_fragment(*placed.block, dx, dy);
                    shift_recorded(placed.since, placed.until, dx, dy);
                    mark_positioned(*placed.block, *placed.style, content_width, block_rtl, containing_height);
                    out.children.push_back(std::move(*placed.block));
                } else if (placed.is_image) {
                    // The border box inside the margin box, the content
                    // (the picture) inside the border and padding.
                    InlineEdges const& e = placed.edges;
                    Box box;
                    box.element = placed.element;
                    box.style = placed.style;
                    box.x = x + e.margin_left;
                    box.y = own_baseline - atomic_above(placed) + e.margin_top;
                    box.width = e.left + placed.content_width + e.right;
                    box.height = e.top + placed.content_height + e.bottom;
                    if (placed.control)
                        fill_control(box, *placed.control, *placed.style);
                    else {
                        box.image = fitted_picture(*placed.element, *placed.style,
                            picture_for(*placed.element, placed.image, placed.content_width, placed.content_height),
                            placed.image_density, box.x + e.left, box.y + e.top, placed.content_width, placed.content_height);
                        attach_media_controls(box, *placed.element, *placed.style, box.x + e.left, box.y + e.top,
                            placed.content_width, placed.content_height);
                    }
                    // An atomic inline box is positioned like any other: its
                    // own offsets move it off the line it was placed on, and
                    // a z-index or an opacity makes it a stacking context.
                    mark_positioned(box, *placed.style, content_width, block_rtl, containing_height);
                    out.children.push_back(std::move(box));
                } else if (!placed.text.empty()) {
                    // The glyphs the run is drawn with, shaped from its text
                    // in reading order before that is turned around below.
                    std::shared_ptr<text::ShapedText const> shaped = std::move(placed.shaped);
                    if (!shaped && !fonts_for(*placed.style).builtin_alone())
                        shaped = shaped_word(*placed.style, placed.text, placed.level);
                    // Rule L2 again, this time inside the run: painting walks
                    // a run from its left edge, so one that reads the other
                    // way is drawn with its characters in the other order.
                    // Every character of the run shares its level, which is
                    // what makes reversing the whole of it the right thing.
                    // Rule L4 comes with it: a bracket that resolved
                    // right-to-left is drawn as the one facing the other way,
                    // which is what keeps a parenthesized aside looking
                    // parenthesized after its ends have swapped.
                    if (placed.level & 1) {
                        std::reverse(placed.text.begin(), placed.text.end());
                        for (char32_t& code_point : placed.text)
                            code_point = bidi_mirrored(code_point);
                    }
                    out.runs.push_back(TextRun { x, own_baseline + alphabetic_below(*placed.style), std::move(placed.text), placed.style,
                        placed.element, &fonts_for(*placed.style), width, frame_mode });
                    out.runs.back().source = placed.source;
                    out.runs.back().root_shift
                        = own_baseline + alphabetic_below(*placed.style) - (baseline + alphabetic_below(block_style));
                    out.runs.back().source_from = placed.source_from;
                    out.runs.back().source_reversed = (placed.level & 1) != 0;
                    out.runs.back().shaped = std::move(shaped);
                }
                entry_left[i] = x;
                x += width;
                entry_right[i] = x;
                run_to[i] = out.runs.size();
                child_to[i] = out.children.size();
            }
            // The inline boxes that ran along this line: a box still open at
            // its end stops here and opens again on the next, as CSS 2.1
            // §8.4 breaks it. Each is drawn around the content area its own
            // font gives it, its padding and border outside that.
            for (std::size_t d = 0; d < open_boxes.size(); ++d) {
                OpenBox const& box = open_boxes[d];
                box_runs.push_back(BoxRun { box.style, box.element, box.from, line.size(),
                    box.opened_here, false, d, box.order });
            }
            // Which fragment each box run left in `out.children`, so a
            // relatively positioned one can be shifted with its content once
            // every run on the line has its box. Absent when the box draws
            // nothing — it is still shifted, through its content.
            std::vector<std::optional<std::size_t>> box_fragment(box_runs.size());
            std::vector<std::size_t> paint_order(box_runs.size());
            std::iota(paint_order.begin(), paint_order.end(), std::size_t { 0 });
            std::stable_sort(paint_order.begin(), paint_order.end(),
                [&](std::size_t a, std::size_t b) { return box_runs[a].order < box_runs[b].order; });
            for (std::size_t const r : paint_order) {
                BoxRun const& run = box_runs[r];
                ComputedStyle const& s = *run.style;
                // (A positioned box is kept though it draws nothing: it is
                // the containing block of what is absolutely positioned in
                // it, which is placed by where its pieces came to stand.)
                if (!paints_anything(s) && !inline_box_makes_layer(s) && !holds_absolute_inline(s))
                    continue; // nothing to draw, and nothing to hold: no box at all
                // The room the entries inside the box actually occupy. In
                // one direction they are contiguous and this is where the
                // box opened and where it closed; where the line changes
                // direction inside it they are not, and the box is drawn
                // around all of them rather than in the several pieces the
                // specification asks for.
                std::size_t const first = std::min(run.from, line.size());
                std::size_t const last = std::min(run.to, line.size());
                float left = entry_left[first];
                float right = entry_left[first];
                for (std::size_t i = first; i < last; ++i) {
                    left = std::min(left, entry_left[i]);
                    right = std::max(right, entry_right[i]);
                }
                // The side a box opens on is its own direction's start.
                bool const rtl_box = s.direction == css::Direction::Rtl;
                bool const left_edge = rtl_box ? run.closed_here : run.opened_here;
                bool const right_edge = rtl_box ? run.opened_here : run.closed_here;
                left += left_edge ? resolve(s.margin_left, content_width) : 0.0f;
                right -= right_edge ? resolve(s.margin_right, content_width) : 0.0f;
                text::FaceMetrics const face = fonts_for(s).primary().metrics(s.font_size);
                // The box's own baseline: where it stands when it is
                // aligned through itself, else where the box it is in
                // stands (see AlignNode).
                Standing box_stands;
                if (first < last) {
                    AlignNode const* node = line[first].aligned.get();
                    if (node && node->atomic)
                        node = node->parent.get();
                    AlignNode const* own = node;
                    while (own && own->style != run.style)
                        own = own->parent.get();
                    box_stands = standing_of(standing_of, own ? own : node);
                }
                float const text_baseline = baseline_of(box_stands) + alphabetic_below(s);
                // text-box-trim on an inline box (css-inline-3 §6.2): its
                // content edge on a trimmed side is the edge text-box-edge
                // names instead of the text's own. The block-start side is
                // the under one where the lines' over side faces the block
                // end.
                float over = face.ascent;
                float under = face.descent;
                if (s.text_box_trim != 0) {
                    TextBoxEdges const edges = text_box_edges(s, false);
                    bool const over_first = line_over_at_block_start(frame_mode);
                    if (s.text_box_trim & (over_first ? 1 : 2))
                        over = edges.over;
                    if (s.text_box_trim & (over_first ? 2 : 1))
                        under = edges.under;
                }
                float const top = text_baseline - over - resolve(s.padding_top, content_width)
                    - s.border_top.width;
                float const bottom = text_baseline + under + resolve(s.padding_bottom, content_width)
                    + s.border_bottom.width;
                // Where the box was broken it has no edge: the line it
                // carries on to draws neither the border it never reached
                // nor the one it has not come to yet.
                ComputedStyle const* drawn = run.style;
                if (!left_edge || !right_edge) {
                    std::shared_ptr<ComputedStyle> const copy = owned_copy(s);
                    if (!left_edge)
                        copy->border_left.width = 0;
                    if (!right_edge)
                        copy->border_right.width = 0;
                    drawn = copy.get();
                }
                Box box;
                box.element = run.element;
                box.style = drawn;
                box.x = left;
                box.y = top;
                box.width = std::max(0.0f, right - left);
                box.height = std::max(0.0f, bottom - top);
                if (frame_mode == css::WritingMode::HorizontalTb) {
                    box.open_left = !left_edge;
                    box.open_right = !right_edge;
                }
                box_fragment[r] = out.children.size();
                out.children.push_back(std::move(box));
            }
            // CSS 2.1 §9.4.3: a relatively positioned inline box moves with
            // everything inside it and leaves the line where it was — the
            // content after it does not close the gap. The runs are walked
            // innermost first (a box closes before the one around it), so an
            // outer shift lands on top of an inner one; a box nested inside
            // this one rides along, since its entries are inside this one's.
            for (std::size_t r = 0; r < box_runs.size(); ++r) {
                BoxRun const& run = box_runs[r];
                ComputedStyle const& s = *run.style;
                if (s.position != css::Position::Relative)
                    continue;
                float const dx = relative_dx(s, content_width, block_rtl);
                // (Where the finished line is turned over inside its own
                // box, below, a move across the lines is turned with it:
                // it is made the other way here so that it ends up the
                // way it was asked for.)
                float const dy = line_over_at_block_start(frame_mode) ? relative_dy(s, containing_height)
                                                                     : -relative_dy(s, containing_height);
                if (dx == 0 && dy == 0)
                    continue;
                std::size_t const from = std::min(run.from, line.size());
                std::size_t const to = std::min(run.to, line.size());
                // ⚠ The box is NOT flagged positioned. Its own fragment is
                // only the paint behind the line — the text is in the
                // block's runs — so moving the fragment into the positioned
                // layer would draw the background over the words it belongs
                // to. Promoting an inline box properly means carrying its
                // runs into the layer with it; until then the shift is what
                // §9.4.3 asks for and the layer stays as it was.
                if (std::optional<std::size_t> const own = box_fragment[r])
                    out.children.links()[*own].shift(dx, dy);
                // Entry by entry, since what each left behind is no longer
                // one stretch of `out.runs` once the line has been reordered.
                for (std::size_t k = from; k < to; ++k) {
                    for (std::size_t i = run_from[k]; i < run_to[k]; ++i) {
                        out.runs[i].x += dx;
                        out.runs[i].baseline_y += dy;
                    }
                    for (std::size_t i = child_from[k]; i < child_to[k]; ++i)
                        out.children.links()[i].shift(dx, dy);
                }
                // The boxes inside this one have their fragments past the
                // line's own entries, so they are shifted by name. A box is
                // inside this one when it stood deeper and its entries are
                // within its ends: closing order alone would miss a nested
                // box that is still open where the line runs out, since
                // those are recorded outermost first.
                for (std::size_t inner = 0; inner < box_runs.size(); ++inner) {
                    if (inner == r || box_runs[inner].depth <= run.depth)
                        continue;
                    if (box_runs[inner].from < from || box_runs[inner].to > to)
                        continue;
                    if (std::optional<std::size_t> const nested = box_fragment[inner])
                        out.children.links()[*nested].shift(dx, dy);
                }
            }
            // The line is finished. In a frame whose ascenders point at the
            // block end, everything on it is turned over within the line's
            // own box — the baselines and, rigidly, the boxes that sat on
            // it — so that the quarter turn the glyphs take on the page
            // lands their ink back inside the line.
            // The line's own baseline, as the block reports it, is the
            // alphabetic one of its first available font.
            float line_baseline = baseline + alphabetic_below(block_style);
            if (!line_over_at_block_start(frame_mode)) {
                float const across = 2 * y + line_height;
                for (std::size_t r = runs_before; r < out.runs.size(); ++r)
                    out.runs[r].baseline_y = across - out.runs[r].baseline_y;
                for (std::size_t c = children_before; c < out.children.size(); ++c) {
                    BoxLink& box = out.children.links()[c];
                    box.shift(0, across - 2 * box->y - box->height);
                }
                line_baseline = across - line_baseline;
            }
            // The line's number goes on every run it made, and the clamp
            // around it, if any, counts it (css-overflow-4 §6).
            std::uint32_t const line_number = ++next_line;
            for (std::size_t r = runs_before; r < out.runs.size(); ++r)
                out.runs[r].line = line_number;
            for (std::size_t c = children_before; c < out.children.size(); ++c)
                out.children.edit(c).line = line_number;
            // A block that ends its lines in an ellipsis keeps where each
            // one's box is: the painter ends the line there.
            if (ends_lines_in_ellipsis(block_style) && frame_mode == css::WritingMode::HorizontalTb) {
                float const start = paragraph_rtl ? 0.0f : indent_now();
                float const end = paragraph_rtl ? indent_now() : 0.0f;
                float const box_left = line_left - start;
                float const box_right = line_left + line_avail + end;
                out.lines.push_back(Fragment::LineBox { line_number, line_baseline,
                    std::max(0.0f, box_left - content_x), std::max(0.0f, content_x + content_width - box_right),
                    y, y + line_height });
            } else if (frame_mode == css::WritingMode::HorizontalTb) {
                out.lines.push_back(Fragment::LineBox { line_number, line_baseline, 0, 0, y, y + line_height });
            }
            if (!line_clamps.empty() && !line_clamps.back().barrier) {
                LineClamp& clamp = line_clamps.back();
                if (clamp.remaining > 0) {
                    if (--clamp.remaining == 0) {
                        clamp.cut_line = line_number;
                        clamp.cut_bottom = y + line_height;
                        {
                            TextBoxEdges const edges = text_box_edges(line_style, central);
                            clamp.cut_end_room = line_over_at_block_start(frame_mode) ? line_bottom - above - edges.under
                                                                                      : above - line_top - edges.over;
                        }
                        clamp.cut_baseline = runs_before < out.runs.size()
                            ? std::optional<float>(out.runs[runs_before].baseline_y)
                            : std::nullopt;
                    }
                } else {
                    clamp.more = true;
                }
            }
            // An inline box that makes a paint layer takes its words with
            // it. Its fragment is otherwise only the paint behind the
            // line — the content is in the block's own lists — so flagging
            // it and leaving them there would draw its background over the
            // words it belongs to. Every run and every box this line left
            // behind is claimed by the innermost inline box that both holds
            // it and makes a layer; the boxes are walked innermost first so
            // that a nested one is packed before the box around it and
            // travels inside it. Everything is already in page
            // coordinates, so nothing is measured again.
            //
            // ⛔ This runs after the turn-over above, which mirrors exactly
            // the runs and children it moves away — and each of those needs
            // its own mirror about the line, not the rigid one its box
            // would carry it through.
            if (!box_runs.empty()) {
                std::vector<std::size_t> innermost_first;
                for (std::size_t r = 0; r < box_runs.size(); ++r) {
                    if (inline_box_makes_layer(*box_runs[r].style) && box_fragment[r])
                        innermost_first.push_back(r);
                }
                std::stable_sort(innermost_first.begin(), innermost_first.end(),
                    [&](std::size_t a, std::size_t b) { return box_runs[a].depth > box_runs[b].depth; });
                // Claimed once and once only: a run already inside a nested
                // box is not on the line any more, and the compaction at the
                // end is what actually takes the claimed entries out of the
                // block's lists — splicing as each box was packed would move
                // every index still to be read.
                std::vector<bool> claimed_run(out.runs.size() - runs_before, false);
                std::vector<bool> claimed_child(out.children.size() - children_before, false);
                for (std::size_t const r : innermost_first) {
                    BoxRun const& run = box_runs[r];
                    std::size_t const own = *box_fragment[r];
                    std::size_t const from = std::min(run.from, line.size());
                    std::size_t const to = std::min(run.to, line.size());
                    std::vector<std::size_t> runs;
                    std::vector<std::size_t> children;
                    for (std::size_t k = from; k < to; ++k) {
                        for (std::size_t i = run_from[k]; i < run_to[k]; ++i) {
                            if (!claimed_run[i - runs_before])
                                runs.push_back(i);
                        }
                        for (std::size_t i = child_from[k]; i < child_to[k]; ++i) {
                            if (!claimed_child[i - children_before])
                                children.push_back(i);
                        }
                    }
                    // The boxes inside this one are past the line's entries,
                    // so they join by name — with whatever they have already
                    // packed inside them.
                    for (std::size_t inner = 0; inner < box_runs.size(); ++inner) {
                        if (inner == r || box_runs[inner].depth <= run.depth)
                            continue;
                        if (box_runs[inner].from < from || box_runs[inner].to > to)
                            continue;
                        std::optional<std::size_t> const nested = box_fragment[inner];
                        if (nested && !claimed_child[*nested - children_before])
                            children.push_back(*nested);
                    }
                    // In the order the block recorded them, which is the
                    // order they are painted in.
                    std::sort(children.begin(), children.end());
                    Box& box = out.children.edit(own);
                    for (std::size_t const i : runs) {
                        claimed_run[i - runs_before] = true;
                        box.runs.push_back(std::move(out.runs[i]));
                    }
                    for (std::size_t const i : children) {
                        claimed_child[i - children_before] = true;
                        box.children.push_back(std::move(out.children.links()[i]));
                    }
                    ComputedStyle const& s = *run.style;
                    box.positioned = s.positioned();
                    box.z_index = s.z_index.value_or(0);
                    box.stacking_context
                        = (s.positioned() && s.z_index.has_value()) || s.effects_stack();
                    // The relative shift was applied above, to the fragment
                    // and to its content separately, while they were still
                    // apart. No transform is: an inline box that is not
                    // replaced is not transformable (css-transforms-1 §2).
                }
                compact(out.runs, runs_before, claimed_run);
                compact(out.children.links(), children_before, claimed_child);
            }
            box_runs.clear();
            for (OpenBox& box : open_boxes) {
                box.from = 0; // it starts the next line at its left edge
                box.opened_here = false;
            }
            out.last_baseline = line_baseline;
            if (!out.first_baseline)
                out.first_baseline = line_baseline;
            y += line_height;
            line.clear();
            line_width = 0;
            first_line = false; // the indent was this line's alone
            children_after_line = out.children.size();
            floats_after_line = floats.floats.size();
            start_line();
            place_pending();
        };

        // A line beside a float is short: content that would fit the full
        // width but not this line starts the line below the float instead.
        auto const widen_for = [&](float needed) {
            while (line.empty() && past_line_end(needed) && line_avail < content_width) {
                std::optional<float> const next = floats.next_line_place(y);
                if (!next)
                    break;
                y = *next;
                start_line();
            }
        };

        // An item a line may end in front of, met with something on the
        // line already: where the line could end, should a later item on
        // it turn out to allow no end in front of itself.
        // A line ending in front of an item may end with a hyphen: when the
        // text before it — past the edges of inline boxes and the boxes out
        // of the flow, which take no room — is a word that hyphenates after
        // itself. The hyphen takes room on the line.
        auto const soft_hyphen_before = [&](std::size_t index) -> InlineItem const* {
            for (std::size_t k = index; k-- > 0;) {
                InlineItem const& before = items[k];
                if (before.kind == InlineItem::Kind::BoxStart || before.kind == InlineItem::Kind::BoxEnd
                    || before.kind == InlineItem::Kind::Absolute || before.kind == InlineItem::Kind::Float)
                    continue;
                return hyphenates_after(before) ? &before : nullptr;
            }
            return nullptr;
        };
        // The text around a word in its paragraph, for a word whose letters
        // may join (a script that joins starts at U+0600): what the words
        // and spaces next to it end and start with, across the edges of
        // inline boxes, up to an atomic box, a break or a float.
        auto const word_context = [&](std::size_t index, std::u32string_view word, std::u32string& before,
                                      std::u32string& after) { word_context_of(items, index, word, before, after); };
        // A word split by inline boxes that change nothing of how it is
        // shaped — the same faces, size and spacing, the same level and
        // vertical alignment, no margin, border or padding at the boxes'
        // edges, and no place to break between — is shaped whole and drawn
        // a part per box (css-text-3 §7.3): "of<span>f</span>ice" keeps its
        // ligature, an Arabic lam and alef in two spans their ligature. The
        // part `index` takes of it, or null for a word that is whole.
        auto const shaped_across_boxes = [&](std::size_t index, std::uint8_t level)
            -> std::shared_ptr<text::ShapedText const> {
            InlineItem const& item = items[index];
            text::FontStack const& stack = fonts_for(*item.style);
            if (stack.builtin_alone())
                return nullptr;
            auto const level_of = [&](std::size_t k) {
                return k < item_levels.size() ? item_levels[k] : std::uint8_t { 0 };
            };
            auto const same = [&](InlineItem const& other, std::size_t k) {
                ComputedStyle const& a = *item.style;
                ComputedStyle const& b = *other.style;
                return other.kind == InlineItem::Kind::Word && &fonts_for(b) == &stack && a.font_size == b.font_size
                    && a.letter_spacing == b.letter_spacing && a.word_spacing == b.word_spacing
                    && same_font_features(a, b) && other.aligned == item.aligned && level_of(k) == level;
            };
            auto const passes = [&](InlineItem const& edge) {
                if (edge.kind != InlineItem::Kind::BoxStart && edge.kind != InlineItem::Kind::BoxEnd)
                    return false;
                // Only the edge the box opens or closes with counts.
                InlineEdges const edges = inline_edges(*edge.style, content_width);
                bool const opens = edge.kind == InlineItem::Kind::BoxStart;
                bool const left_side = opens != (edge.style->direction == css::Direction::Rtl);
                return left_side ? edges.margin_left == 0 && edges.left == 0 : edges.right == 0 && edges.margin_right == 0;
            };
            // The words of the group, from `first` to `last`.
            std::size_t first = index;
            for (std::size_t k = index; k-- > 0;) {
                if (passes(items[k]))
                    continue;
                if (!same(items[k], k) || items[first].break_before)
                    break;
                first = k;
            }
            std::size_t last = index;
            for (std::size_t k = index + 1; k < items.size(); ++k) {
                if (passes(items[k]))
                    continue;
                if (!same(items[k], k) || items[k].break_before)
                    break;
                last = k;
            }
            if (first == last)
                return nullptr;
            std::u32string whole;
            std::size_t from = 0;
            std::size_t to = 0;
            for (std::size_t k = first; k <= last; ++k) {
                if (items[k].kind != InlineItem::Kind::Word)
                    continue;
                if (k == index)
                    from = whole.size();
                whole += drawn_text(items[k].text, true);
                if (k == index)
                    to = whole.size();
            }
            std::u32string before;
            std::u32string after;
            std::u32string unused;
            word_context(first, whole, before, unused);
            word_context(last, whole, unused, after);
            std::shared_ptr<text::ShapedText const> const shaped = shaped_word(*item.style, whole, level, before, after);
            return text::part_of(*shaped, from, to);
        };
        auto const hyphen_overflows = [&](std::size_t index) {
            InlineItem const* const word = soft_hyphen_before(index);
            return word && past_line_end(line_width + measure(*word->style, hyphen_text(*word->style)));
        };
        // The line is ending at a soft wrap: the last text on it takes its
        // hyphen when its word hyphenates after itself.
        auto const hyphenate_line_end = [&] {
            for (std::size_t k = line.size(); k-- > 0;) {
                Placed& placed = line[k];
                if (placed.box_edge)
                    continue;
                if (placed.soft_hyphen) {
                    std::u32string const hyphen = hyphen_text(*placed.style);
                    float hyphen_width = measure(*placed.style, hyphen);
                    // Shaped with the text before it, as it is drawn: the
                    // width is the whole's less what the text had.
                    if (placed.shaped) {
                        placed.shaped = shaped_word(*placed.style, placed.text + hyphen, placed.level);
                        hyphen_width = placed.shaped->width - placed.width;
                    }
                    placed.text += hyphen;
                    placed.width += hyphen_width;
                    line_width += hyphen_width;
                    placed.soft_hyphen = false;
                }
                return;
            }
        };
        auto const note_opportunity = [&](std::size_t index) {
            if (!allow_wrap || !items[index].break_before || line.empty())
                return;
            // A place whose hyphen would not fit gives way to an earlier
            // one; with none before it, the line ends there all the same and
            // the hyphen overflows, as browsers break.
            if (opportunity && hyphen_overflows(index))
                return;
            opportunity = Opportunity { index, line.size(), line_width, open_boxes, box_runs.size(),
                line_absolutes.size() };
        };
        // Ends the line in front of an item it has no room for, when a line
        // may end there. When none may, and the line could end at an
        // earlier item — with nothing since that must not be laid out twice:
        // an inline-block or a float (an absolute box is only recorded, and
        // a second record of it replaces the first) — the line ends there
        // instead, and the answer is that item, for the loop to read from
        // again. A line with no place to end at all is one unbreakable run
        // with the item: under `overflow-wrap: normal` the item stays on it
        // and overflows (css-text-3 §5.5), which is what keeps a word cut
        // where its bidi level changes whole; where an emergency break is
        // allowed the line ends in front of the item anyway, and the word
        // is then sliced below.
        auto const end_line_before = [&](std::size_t index) -> std::optional<std::size_t> {
            // No line may end in front of the item, or only with a hyphen
            // that does not fit: an earlier place on the line wins.
            bool const spoiled = !items[index].break_before || hyphen_overflows(index);
            if (spoiled && opportunity && opportunity->item < index) {
                bool clean = true;
                for (std::size_t k = opportunity->item; k <= index; ++k) {
                    InlineItem::Kind const kind = items[k].kind;
                    if (kind == InlineItem::Kind::Float || kind == InlineItem::Kind::Block
                        || kind == InlineItem::Kind::Table)
                        clean = false;
                }
                if (clean) {
                    std::size_t const again = opportunity->item;
                    line.erase(line.begin() + static_cast<std::ptrdiff_t>(opportunity->entries), line.end());
                    line_width = opportunity->width;
                    open_boxes = opportunity->open_boxes;
                    box_runs.resize(opportunity->box_runs);
                    line_absolutes.resize(opportunity->absolutes);
                    hyphenate_line_end();
                    flush_line();
                    return again;
                }
            }
            // The item may allow the emergency, or what stands in front of
            // it: the end of an `overflow-wrap: anywhere` span is a place a
            // line may end when nothing else is.
            auto const may_slice = [](ComputedStyle const& style) {
                return style.overflow_wrap != css::OverflowWrap::Normal
                    || style.word_break == css::WordBreak::BreakWord;
            };
            bool const emergency = may_slice(*items[index].style) || (index > 0 && may_slice(*items[index - 1].style));
            if (!items[index].break_before && !opportunity && !emergency)
                return std::nullopt;
            if (items[index].break_before)
                hyphenate_line_end();
            flush_line();
            return std::nullopt;
        };

        // An opportunity is only ever noted with something on the line, so
        // the item to read again is never the first: stepping back one and
        // letting the loop step forward lands on it.
        std::map<ComputedStyle const*, ComputedStyle const*> first_line_made;
        for (std::size_t index = 0; index < items.size(); ++index) {
            // On the first line, with a ::first-line style, each item wears
            // its first-line variant; an item taken up again for the next
            // line, after the first ended in front of it, wears its own.
            std::optional<InlineItem> first_line_item;
            InlineItem const* source_item = &items[index];
            // Only what is on the line takes it: text and the inline boxes
            // around it, not a float, an out-of-flow box or an atomic box.
            InlineItem::Kind const kind = source_item->kind;
            bool const on_line = kind == InlineItem::Kind::Word || kind == InlineItem::Kind::Space
                || kind == InlineItem::Kind::BoxStart || kind == InlineItem::Kind::BoxEnd
                || kind == InlineItem::Kind::HardBreak;
            if (first_line && block_style.first_line && source_item->style && on_line) {
                first_line_item.emplace(*source_item);
                first_line_item->style = first_line_variant(source_item->style, block_style, first_line_made);
                source_item = &*first_line_item;
            }
            InlineItem const& item = *source_item;
            current_level = item_levels.empty() ? 0 : item_levels[index];
            if (item.kind == InlineItem::Kind::Absolute) {
                // Its static position. The two are different rectangles
                // (css-position-3 §3.5.2): an inline-level box would have
                // begun where the line stands, so it takes the line's own
                // origin; a block-level one would have been a block in this
                // block, so it spans the content box and takes neither the
                // first line's indent nor the room a float leaves — an
                // intruding float shortens line boxes, not a block's border
                // box, and an indent moves one line, not the block. It goes
                // on the line below (taken as one line tall when this line
                // holds anything).
                bool const inline_level = item.style->blockified;
                bool const static_rtl = inline_level
                    ? paragraph_rtl
                    : block_style.direction == css::Direction::Rtl;
                float const static_x = inline_level
                    ? (paragraph_rtl ? line_left + line_avail - line_width : line_left + line_width)
                    : (static_rtl ? content_x + content_width : content_x);
                // The line it follows is as tall as the tallest of the
                // inline boxes open on it asks.
                float line_tall = line_height_of(block_style);
                for (OpenBox const& open : open_boxes)
                    line_tall = std::max(line_tall, line_height_of(*open.style));
                float const static_y = inline_level || line.empty() ? y : y + line_tall;
                unsigned const serial
                    = record_out_of_flow(*item.element, *item.style, std::make_pair(static_x, static_y), static_rtl);
                if (inline_level)
                    line_absolutes.push_back({ serial, line.size(), static_x });
                else if (!open_boxes.empty())
                    give_block_static_area(serial, static_x, static_x, static_y, static_rtl, line_height_of(*open_boxes.back().style));
                else
                    give_block_static_area(serial, content_x, content_x + content_width, static_y, static_rtl);
                continue;
            }
            if (item.kind == InlineItem::Kind::BoxStart || item.kind == InlineItem::Kind::BoxEnd) {
                // The box's edge — its margin, border and padding on that
                // side — takes room on the line where it opens or closes. A
                // side that asks for none leaves no entry behind, so a box
                // that neither spaces nor draws is invisible to the line; the
                // run's ends still bracket what is inside it either way.
                bool const opening = item.kind == InlineItem::Kind::BoxStart;
                if (opening && item.resumed) {
                    open_boxes.push_back(OpenBox { item.style, item.element, line.size(), false, boxes_opened++ });
                    continue;
                }
                float const edge = inline_edge(*item.style, opening, content_width);
                note_opportunity(index);
                if (allow_wrap && edge > 0 && !line.empty() && past_line_end(line_width + edge)) {
                    if (std::optional<std::size_t> const again = end_line_before(index)) {
                        index = *again - 1;
                        continue;
                    }
                    // The first line ended in front of this item: it is
                    // read again in its own style, not the first line's.
                    if (first_line_item && !first_line) {
                        --index;
                        continue;
                    }
                }
                if (opening)
                    open_boxes.push_back(OpenBox { item.style, item.element, line.size(), true, boxes_opened++ });
                if (edge > 0) {
                    Placed placed({}, item.style, false, edge, item.element);
                    placed.box_edge = true;
                    placed.edge_opens = opening;
                    placed.aligned = item.aligned;
                    place(std::move(placed));
                    line_width += edge;
                }
                if (!opening) {
                    if (!open_boxes.empty()) {
                        OpenBox const box = open_boxes.back();
                        open_boxes.pop_back();
                        box_runs.push_back(BoxRun { box.style, box.element, box.from, line.size(),
                            box.opened_here, true, open_boxes.size(), box.order });
                    } else {
                        // A box that opened before these items: CSS 2.1
                        // §9.2.1.1 broke it around a block, and this run is
                        // what comes after. It closes here without opening.
                        box_runs.push_back(BoxRun { item.style, item.element, 0, line.size(), false,
                            true, open_boxes.size(), --boxes_closed_unopened });
                    }
                }
                continue;
            }
            if (item.kind == InlineItem::Kind::SoftBreak) {
                // A block inside inline content: what came before it is the
                // last line of an anonymous block of its own.
                if (!line.empty())
                    flush_line(true);
                continue;
            }
            if (item.kind == InlineItem::Kind::HardBreak) {
                flush_line(true);
                // The break ends a paragraph, so the next one reads its own
                // direction from the text that follows it.
                if (plaintext)
                    paragraph_rtl = paragraph_from(index + 1);
                if (item.clear != css::Clear::None) {
                    y = floats.cleared_y(item.clear, y);
                    end_clear = item.clear;
                    start_line();
                }
                continue;
            }
            if (item.kind == InlineItem::Kind::Word && item.initial_letter && first_line && !indent_spent
                && std::all_of(line.begin(), line.end(), [](Placed const& placed) { return placed.box_edge; })) {
                // The block's initial letter, with the punctuation the
                // first letter takes along.
                std::u32string text = item.text;
                while (index + 1 < items.size() && items[index + 1].kind == InlineItem::Kind::Word && items[index + 1].initial_letter)
                    text += items[++index].text;
                place_initial_letter(std::move(text), item);
                start_line();
                continue;
            }
            if (item.kind == InlineItem::Kind::Float) {
                // At the top of the current line when it fits beside what the
                // line holds, else under the line once it is complete.
                float const outer = float_width(*item.element, *item.style, content_width).outer();
                // Once one float waits for the line's end, the floats after
                // it on the line wait too: none may sit higher than an
                // earlier one.
                if (!pending_floats.empty() || (!line.empty() && past_line_end(line_width + outer))) {
                    pending_floats.push_back(&item);
                    continue;
                }
                place_float(*item.element, *item.style, content_x, content_x + content_width, y,
                    list_depth, floats, out, block_rtl, containing_height);
                start_line();
                continue;
            }
            if (item.kind == InlineItem::Kind::Block || item.kind == InlineItem::Kind::Table) {
                // An inline-block: shrink-to-fit wide like a float, laid
                // out at the origin now and moved onto the line at flush;
                // its margin box is what the line holds, and it sits on the
                // baseline of its last line box (CSS 2.1 §10.8.1) — its
                // bottom margin edge when it has no line or clips its
                // overflow. An anonymous inline-table
                // is the same box, shrink-to-fit from its own measures.
                bool const anonymous_table = item.kind == InlineItem::Kind::Table;
                FloatWidth measure;
                if (anonymous_table) {
                    Intrinsic const intrinsic = table_intrinsic_widths(item.nodes, *item.style, item.element);
                    measure.border_box = std::min(std::max(intrinsic.min, content_width), intrinsic.max);
                } else {
                    measure = float_width(*item.element, *item.style, content_width);
                }
                float const outer = measure.outer();
                note_opportunity(index);
                if (allow_wrap && !line.empty() && past_line_end(line_width + outer)) {
                    if (std::optional<std::size_t> const again = end_line_before(index)) {
                        index = *again - 1;
                        continue;
                    }
                    // The first line ended in front of this item: it is
                    // read again in its own style, not the first line's.
                    if (first_line_item && !first_line) {
                        --index;
                        continue;
                    }
                }
                if (allow_wrap)
                    widen_for(outer);
                Placed placed({}, item.style, false, outer, item.element);
                placed.aligned = item.aligned;
                placed.since = next_serial;
                BlockOptions options;
                options.content_width = measure.shrink;
                options.zero_auto_margins = true;
                options.own_context = true;
                FloatContext own_floats;
                Box box = anonymous_table
                    ? layout_table(nullptr, item.element, item.nodes, *item.style, 0, 0, content_width, list_depth,
                          own_floats, options)
                    : layout_block(*item.element, *item.style, 0, 0, content_width, list_depth, own_floats,
                          options);
                placed.until = next_serial;
                if (std::optional<float> const lowest = own_floats.lowest_bottom())
                    box.height = std::max(box.height, *lowest - box.y);
                float const margin_top = resolve(item.style->margin_top, content_width);
                float const margin_bottom = resolve(item.style->margin_bottom, content_width);
                float const margin_height = margin_top + box.height + margin_bottom;
                placed.ascent = margin_height;
                if (box.last_baseline) {
                    // The line is set as if its over side were the block
                    // start and turned over when it is finished; the box is
                    // moved rigidly, not mirrored, so in a frame whose
                    // ascenders face the block end its baseline is measured
                    // from that end before the line turns it.
                    float line_ascent = margin_top + (*box.last_baseline - box.y);
                    if (!line_over_at_block_start(frame_mode))
                        line_ascent = margin_height - line_ascent;
                    bool const clips = item.style->overflow != css::Overflow::Visible
                        && item.style->overflow_applies;
                    // One that clips its overflow sits on its bottom margin
                    // edge, as CSS 2.1 §10.8.1 has it and every shipping
                    // engine does (CSS 2.2's "the higher of the two" is
                    // followed by none of them). A button keeps the
                    // baseline of what it holds either way, and so does a
                    // box whose baseline-source names one of its lines
                    // (css-inline-3 §4.3).
                    bool const own_line = (item.element && (item.element->is_html("button") || item.element->is_html("input")))
                        || item.style->vertical_align.source != css::VerticalAlign::Source::Auto;
                    placed.ascent = !clips ? line_ascent : own_line ? std::min(line_ascent, margin_height) : margin_height;
                    // Its lines' central baseline, where they run the way the
                    // line it sits on does: half of what its font's ascent
                    // exceeds its descent by above the alphabetic one.
                    if (!clips && physical(item.style)->writing_mode == frame_mode) {
                        text::FaceMetrics const metrics = fonts_for(*item.style).primary().metrics(item.style->font_size);
                        placed.central_ascent = line_ascent - (metrics.ascent - metrics.descent) / 2.0f;
                    }
                }
                placed.descent = margin_height - placed.ascent;
                placed.block = std::move(box);
                place(std::move(placed));
                line_width += outer;
                continue;
            }
            if (item.kind == InlineItem::Kind::Control) {
                // An atomic box on the baseline, like a picture; its own
                // size holds its border and padding, its margins go around.
                ControlSpec spec = control_spec(*item.element, *item.style, content_width);
                InlineEdges edges = inline_edges(*item.style, content_width);
                edges.left = edges.right = edges.top = edges.bottom = 0;
                float const width = edges.margin_left + spec.size.width + edges.margin_right;
                note_opportunity(index);
                if (allow_wrap && !line.empty() && past_line_end(line_width + width)) {
                    if (std::optional<std::size_t> const again = end_line_before(index)) {
                        index = *again - 1;
                        continue;
                    }
                    // The first line ended in front of this item: it is
                    // read again in its own style, not the first line's.
                    if (first_line_item && !first_line) {
                        --index;
                        continue;
                    }
                }
                if (allow_wrap)
                    widen_for(width);
                Placed placed({}, item.style, false, width, item.element);
                placed.aligned = item.aligned;
                placed.edges = edges;
                placed.content_width = spec.size.width;
                placed.content_height = spec.size.height;
                placed.image_height = edges.margin_top + spec.size.height + edges.margin_bottom;
                placed.is_image = true;
                if (spec.box.kind != ControlKind::Checkbox && spec.box.kind != ControlKind::Radio
                    && spec.box.kind != ControlKind::TextArea && spec.box.kind != ControlKind::Hidden) {
                    // Where fill_control draws the text: its line centered
                    // in the room the padding leaves.
                    float const text_line = line_height_of(*item.style);
                    placed.text_baseline = edges.margin_top + spec.pad_top
                        + (spec.size.height - spec.pad_top - spec.pad_bottom - text_line) / 2.0f + ascent_in_line(*item.style);
                }
                placed.control = std::move(spec);
                place(std::move(placed));
                line_width += width;
                continue;
            }
            if (item.kind == InlineItem::Kind::Space) {
                // A leading space on a line collapses away, and an inline box
                // opening in front of it does not make it an inner one.
                bool only_edges = true;
                for (Placed const& placed : line) {
                    if (!placed.box_edge)
                        only_edges = false;
                }
                if (only_edges)
                    continue;
                float const width = measure(*item.style, item.text);
                Placed placed(item.text, item.style, true, width, item.element);
                placed.aligned = item.aligned;
                placed.source = item.source;
                placed.source_from = item.source_from;
                place(std::move(placed));
                line_width += width;
                continue;
            }
            if (item.kind == InlineItem::Kind::Image) {
                std::optional<ReplacedSize> const size = replaced_size(*item.element, *item.style,
                    item.image.get(), item.image_density, content_width, containing_height, device_scale,
                    represents_nothing(*item.element), css::is_vertical(frame_mode));
                if (!size)
                    continue;
                // The margin box is what the line holds; the bottom margin
                // edge sits on the baseline (CSS 2.1 §10.8.1).
                InlineEdges const edges = inline_edges(*item.style, content_width);
                float const width = edges.margin_left + edges.left + size->width + edges.right
                    + edges.margin_right;
                note_opportunity(index);
                if (allow_wrap && !line.empty() && past_line_end(line_width + width)) {
                    if (std::optional<std::size_t> const again = end_line_before(index)) {
                        index = *again - 1;
                        continue;
                    }
                    // The first line ended in front of this item: it is
                    // read again in its own style, not the first line's.
                    if (first_line_item && !first_line) {
                        --index;
                        continue;
                    }
                }
                if (allow_wrap)
                    widen_for(width);
                Placed placed({}, item.style, false, width, item.element);
                placed.aligned = item.aligned;
                placed.image = item.image;
                placed.image_density = item.image_density;
                placed.edges = edges;
                placed.content_width = size->width;
                placed.content_height = size->height;
                placed.image_height = edges.margin_top + edges.top + size->height + edges.bottom
                    + edges.margin_bottom;
                placed.is_image = true;
                place(std::move(placed));
                line_width += width;
                continue;
            }
            bool const shapes = !fonts_for(*item.style).builtin_alone();
            std::u32string word = drawn_text(item.text, shapes);
            // How far into the item's text the slices placed so far reached.
            std::uint32_t consumed = 0;
            // Measured as it is drawn: shaped in its level's direction (the
            // shaper mirrors and orders a right-to-left run, rules L2 and
            // L4), with the text around it in the paragraph as the context
            // a joining script's letters take their forms from — across an
            // element's edge, and across a break inside the word, which is
            // shaped as if the word were whole (css-text-3 §5.1).
            std::u32string context_before;
            std::u32string context_after;
            word_context(index, word, context_before, context_after);
            // (Shaped across boxes from the items' own styles: not on a line
            // that wears other ones.)
            std::shared_ptr<text::ShapedText const> shaped
                = first_line && block_style.first_line ? nullptr : shaped_across_boxes(index, current_level);
            if (!shaped || shaped->length != word.size())
                shaped = shaped_word(*item.style, word, current_level, context_before, context_after);
            float width = shaped->width;
            // The spaces the word ends with (see is_trailing_space): where
            // they begin, what they measure, and how much of that hangs past
            // the line's end — all of it, but under break-spaces.
            WhiteSpace const mode = item.style->white_space;
            std::size_t head = trailing_spaces_from(word, mode);
            auto const tail_width = [&] {
                return head < word.size() ? measure(*item.style, std::u32string_view(word).substr(head)) : 0.0f;
            };
            float tail = tail_width();
            float hang = mode == WhiteSpace::BreakSpaces ? 0.0f : tail;
            note_opportunity(index);
            if (allow_wrap && !line.empty() && past_line_end(line_width + width - hang)) {
                if (std::optional<std::size_t> const again = end_line_before(index)) {
                    index = *again - 1;
                    continue;
                }
                // The first line ended in front of this item: it is read
                // again in its own style, not the first line's.
                if (first_line_item && !first_line) {
                    --index;
                    continue;
                }
            }
            if (allow_wrap)
                widen_for(width - hang);
            // word-break: auto-phrase held this word's soft hyphens back
            // (css-text-4 §5.2), but not where it cannot fit a whole line
            // without them: it is hyphenated at the last that fits with its
            // hyphen, or at the first when none does.
            if (allow_wrap && item.style->word_break == css::WordBreak::AutoPhrase
                && item.style->hyphens != css::Hyphens::None) {
                std::u32string remaining = item.text;
                while (line.empty() && past_line_end(width - hang)) {
                    std::u32string const hyphen = hyphen_text(*item.style);
                    float const hyphen_width = measure(*item.style, hyphen);
                    std::size_t chosen = std::u32string::npos;
                    for (std::size_t shy = 0; shy + 1 < remaining.size(); ++shy) {
                        if (remaining[shy] != 0x00AD)
                            continue;
                        float const before_width
                            = measure(*item.style, drawn_text(std::u32string_view(remaining).substr(0, shy), shapes));
                        bool const fits = !past_line_end(before_width + hyphen_width);
                        if (chosen != std::u32string::npos && !fits)
                            break;
                        chosen = shy;
                        if (!fits)
                            break;
                    }
                    if (chosen == std::u32string::npos)
                        break;
                    std::u32string const hyphenated = drawn_text(std::u32string_view(remaining).substr(0, chosen), shapes);
                    float hyphenated_width = measure(*item.style, hyphenated) + hyphen_width;
                    // The hyphen shaped with the text before it, as drawn.
                    std::shared_ptr<text::ShapedText const> sliced;
                    if (!fonts_for(*item.style).builtin_alone()) {
                        sliced = shaped_word(*item.style, hyphenated + hyphen, current_level, context_before);
                        hyphenated_width = sliced->width;
                    }
                    Placed slice(hyphenated + hyphen, item.style, false, hyphenated_width, item.element);
                    slice.shaped = std::move(sliced);
                    slice.aligned = item.aligned;
                    slice.source = item.source;
                    slice.source_from = item.source_from + consumed;
                    place(std::move(slice));
                    line_width += hyphenated_width;
                    flush_line();
                    consumed += static_cast<std::uint32_t>(chosen + 1);
                    remaining.erase(0, chosen + 1);
                    word = drawn_text(remaining, shapes);
                    context_before.clear();
                    shaped = shaped_word(*item.style, word, current_level, {}, context_after);
                    width = shaped->width;
                    head = trailing_spaces_from(word, mode);
                    tail = tail_width();
                    hang = mode == WhiteSpace::BreakSpaces ? 0.0f : tail;
                }
            }
            // overflow-wrap (css-text-3 §5.5): a word too wide for a whole
            // line is sliced where it must be under break-word and anywhere
            // (and word-break: break-word), and left to overflow under
            // normal, the way every browser leaves it.
            bool const slices = item.style->overflow_wrap != css::OverflowWrap::Normal
                || item.style->word_break == css::WordBreak::BreakWord;
            if (allow_wrap && slices && line_avail > 0) {
                // Emergency break: slice a word that cannot fit a whole line,
                // at the last glyph that still fits (one at least). The
                // trailing spaces are never sliced: those that hang are
                // outside the fit already, and those that take their room
                // (break-spaces) go over whole, a break in front of them.
                while (line.empty() && past_line_end(width - hang)) {
                    std::size_t fit = 0;
                    float fit_width = 0;
                    std::shared_ptr<text::ShapedText const> sliced;
                    if (fonts_for(*item.style).builtin_alone()) {
                        // Fixed pitch: the count is a division.
                        float const advance = measure(*item.style, U" ");
                        fit = std::max<std::size_t>(1, static_cast<std::size_t>(line_avail / advance));
                        fit = std::min(fit, head);
                        fit_width = static_cast<float>(fit) * advance;
                    } else {
                        // A whole cluster at a time, never inside one: each
                        // takes the room its characters have in the word.
                        std::vector<float> lefts;
                        std::vector<float> rights;
                        shaped->character_edges(lefts, rights);
                        for (std::size_t i = 0; i < head && i < lefts.size();) {
                            std::size_t const next = std::min(shaped->cluster_end_of(i), head);
                            float cluster_width = 0;
                            for (std::size_t c = i; c < next; ++c)
                                cluster_width += rights[c] - lefts[c];
                            if (fit > 0 && past_line_end(fit_width + cluster_width))
                                break;
                            fit_width += cluster_width;
                            fit = next;
                            i = next;
                        }
                        // Shaped whole, the rest of the word after it as
                        // context: what the slice is drawn as.
                        std::u32string const rest = word.substr(fit) + context_after;
                        sliced = shaped_word(*item.style, std::u32string_view(word).substr(0, fit), current_level,
                            context_before, rest);
                        fit_width = sliced->width;
                    }
                    if (fit >= head) {
                        if (head == word.size())
                            break;
                        fit = head;
                        fit_width = width - tail;
                        sliced = nullptr;
                    }
                    Placed slice(word.substr(0, fit), item.style, false, fit_width, item.element);
                    slice.shaped = std::move(sliced);
                    slice.aligned = item.aligned;
                    slice.source = item.source;
                    slice.source_from = item.source_from + consumed;
                    place(std::move(slice));
                    line_width += fit_width;
                    flush_line();
                    consumed += static_cast<std::uint32_t>(fit);
                    context_before += word.substr(0, fit);
                    word = word.substr(fit);
                    shaped = shaped_word(*item.style, word, current_level, context_before, context_after);
                    width = shaped->width;
                    head = trailing_spaces_from(word, mode);
                    tail = tail_width();
                    hang = mode == WhiteSpace::BreakSpaces ? 0.0f : tail;
                }
            }
            Placed placed(std::move(word), item.style, false, width, item.element);
            if (!fonts_for(*item.style).builtin_alone())
                placed.shaped = std::move(shaped);
            placed.aligned = item.aligned;
            placed.hang = hang;
            placed.source = item.source;
            placed.source_from = item.source_from + consumed;
            placed.soft_hyphen = hyphenates_after(item);
            place(std::move(placed));
            line_width += width;
        }
        if (!line.empty())
            flush_line(true);
        place_pending();
        if ((trim & 2) && end_room) {
            y = end_clear != css::Clear::None ? floats.cleared_y(end_clear, last_line_end - *end_room) : y - *end_room;
            for (std::size_t c = children_after_line; c < out.children.size(); ++c)
                out.children.links()[c].shift(0, -*end_room);
            for (std::size_t f = floats_after_line; f < floats.floats.size(); ++f) {
                floats.floats[f].top -= *end_room;
                floats.floats[f].bottom -= *end_room;
            }
        }
        return y - content_y;
    }

    // --- Margin collapsing through a box (CSS 2.1 §8.3.1) ----------------------

    // Whether a box's top edge lets its first in-flow child's top margin
    // through: no top border or padding, no formatting context of its own,
    // not replaced, not the root.
    // A grid container's items are formatting context roots of their own.
    bool is_grid_item(dom::Element const& element) const
    {
        dom::Element const* const parent = box_parent(element);
        if (!parent)
            return false;
        ComputedStyle const* parent_style = style_of(*parent);
        return parent_style
            && (parent_style->display == Display::Grid || parent_style->display == Display::InlineGrid);
    }

    bool top_edge_collapses(dom::Element const& element, ComputedStyle const& style,
        float containing_width, BlockOptions const& options) const
    {
        // A box that turns the flow is a formatting context of its own
        // (css-writing-modes-4 §7.3): no margin inside it reaches its edges.
        return !options.own_context && !establishes_bfc(style) && physical(&style)->writing_mode == frame_mode
            && style.border_top.width == 0
            && resolve(style.padding_top, containing_width) == 0 && !is_root(element)
            && !shows_replaced(element) && !is_control(element) && !is_grid_item(element);
    }

    // The same for the bottom edge, which also needs an auto height.
    bool bottom_edge_collapses(dom::Element const& element, ComputedStyle const& style,
        float containing_width, BlockOptions const& options) const
    {
        return !options.own_context && !options.content_height && !establishes_bfc(style)
            && physical(&style)->writing_mode == frame_mode && style.border_bottom.width == 0 && resolve(style.padding_bottom, containing_width) == 0
            && style.height.is_auto() && !is_root(element) && !shows_replaced(element)
            && !is_control(element) && !is_grid_item(element);
    }

    // The content width a block child will be given, before float bands.
    float content_width_of(ComputedStyle const& style, float containing_width) const
    {
        float const edges = resolve(style.padding_left, containing_width)
            + resolve(style.padding_right, containing_width) + style.border_left.width
            + style.border_right.width;
        if (style.width.is_auto())
            return std::max(0.0f, containing_width - resolve(style.margin_left, containing_width)
                    - resolve(style.margin_right, containing_width) - edges);
        return std::max(0.0f, resolve(style.width, containing_width));
    }

    // A block with both edges open and nothing in flow inside it: its top
    // and bottom margins meet, and it takes no room of its own.
    bool is_empty_block(dom::Element const& element, ComputedStyle const& style,
        float containing_width) const
    {
        // A cleared box stands where its clearance puts it: not collapsed through.
        if (style.clear != css::Clear::None)
            return false;
        // A generated box is content. So is a marker that goes inside: it
        // makes a line of its own even when the item holds nothing else.
        if (before_of(&style) || after_of(&style))
            return false;
        if (style.display == Display::ListItem
            && style.list_style_position == css::ListStylePosition::Inside
            && !style.list_style_type.is_none())
            return false;
        if (!top_edge_collapses(element, style, containing_width, {})
            || !bottom_edge_collapses(element, style, containing_width, {}))
            return false;
        // Only a box of zero min-height collapses through (CSS 2.1 §8.3.1):
        // one a min-height holds open takes its room in the flow. A
        // percentage has no base here and is none, as it is in layout.
        LengthPercent const& min_height = style.min_height;
        if (!min_height.is_auto() && !min_height.is_content_size()
            && ((min_height.kind == LengthPercent::Kind::Px && min_height.value > 0)
                || (min_height.kind == LengthPercent::Kind::Calc && min_height.value > 0)
                || (min_height.kind == LengthPercent::Kind::Math && resolve(min_height, 0) > 0)))
            return false;
        float const inner_width = content_width_of(style, containing_width);
        return holds_nothing_in_flow(element, inner_width);
    }

    // An inline box that makes no line box by being there (css-inline-3
    // §2.1, the phantom line box): no margin, border or padding at either
    // end along the line, and nothing in it but blank text and boxes that
    // make none either.
    bool is_phantom_inline(dom::Element const& element, ComputedStyle const& style) const
    {
        if (style.display != Display::Inline || atomic_inline_box(element, style) || shows_replaced(element) || drawn_whole(element)
            || element.is_html("br") || has_inline_edges(style) || before_of(&style) || after_of(&style))
            return false;
        for (dom::Node const* child : dom::flat_children(element)) {
            if (child->is_text()) {
                if (!is_blank(static_cast<dom::Text const*>(child)->data))
                    return false;
                continue;
            }
            if (!child->is_element())
                continue;
            auto const& inner = static_cast<dom::Element const&>(*child);
            ComputedStyle const* const inner_style = style_of(inner);
            if (!inner_style || inner_style->display == Display::None)
                continue;
            if (!is_phantom_inline(inner, *inner_style))
                return false;
        }
        return true;
    }

    // The children half of that: nothing but blank text, boxes out of the
    // flow and empty blocks, through display: contents children and their
    // generated boxes.
    bool holds_nothing_in_flow(dom::Element const& element, float inner_width) const
    {
        for (dom::Node const* child : dom::flat_children(element)) {
            if (hidden_by_details(*child))
                continue;
            if (child->is_text()) {
                if (!is_blank(static_cast<dom::Text const*>(child)->data))
                    return false;
                continue;
            }
            if (!child->is_element())
                continue;
            auto const& child_element = static_cast<dom::Element const&>(*child);
            ComputedStyle const* child_style = style_of(child_element);
            if (!child_style || child_style->display == Display::None)
                continue;
            if (is_contents(*child_style)) {
                if (before_of(child_style) || after_of(child_style)
                    || !holds_nothing_in_flow(child_element, inner_width))
                    return false;
                continue;
            }
            if (is_floating(*child_style) || child_style->out_of_flow())
                continue;
            if (is_phantom_inline(child_element, *child_style))
                continue;
            if (!is_block_level(*child_style) || !is_empty_block(child_element, *child_style, inner_width))
                return false;
        }
        return true;
    }

    // Whether an in-flow block-level box lives inside the element, as a
    // child or inside inline boxes (CSS 2.1 §9.2.1.1: an inline box holding
    // a block is broken around it, and the block becomes a block child of
    // the containing block). Floats, out-of-flow boxes and atomic inline
    // boxes (controls, pictures, inline-blocks) hold their contents in.
    bool contains_block_descendant(dom::Element const& element) const
    {
        return contains_block_among(dom::flat_children(element));
    }

    // The same over a run of nodes an anonymous box holds.
    bool contains_block_in(std::vector<dom::Node const*> const& nodes) const
    {
        return contains_block_among(nodes);
    }

    // Both of those: a display: contents element among the nodes holds
    // its blocks for them, its generated boxes and its children being theirs.
    template <typename Nodes>
    bool contains_block_among(Nodes const& nodes) const
    {
        for (dom::Node const* child : nodes) {
            if (!child->is_element())
                continue;
            auto const& child_element = static_cast<dom::Element const&>(*child);
            ComputedStyle const* child_style = style_of(child_element);
            if (!child_style || child_style->display == Display::None)
                continue;
            if (is_contents(*child_style)) {
                css::GeneratedBox const* const own_before = before_of(child_style);
                css::GeneratedBox const* const own_after = after_of(child_style);
                if ((own_before && is_block_level(own_before->style))
                    || (own_after && is_block_level(own_after->style)) || contains_block_descendant(child_element))
                    return true;
                continue;
            }
            if (is_floating(*child_style) || child_style->out_of_flow())
                continue;
            // A table part outside a table gets a block-level anonymous
            // table around it here.
            if (is_block_level(*child_style) || is_table_internal(child_style->display))
                return true;
            if (splits_around_blocks(child_element, *child_style))
                return true;
        }
        return false;
    }

    // An inline box that a block inside it splits: a plain inline element
    // (not a control, a replaced box, an inline-block or a br) holding a
    // block-level descendant, or a block-level generated box of its own.
    bool splits_around_blocks(dom::Element const& element, ComputedStyle const& style) const
    {
        if (is_block_level(style) || is_control(element) || shows_replaced(element) || is_atomic_inline(style)
            || element.is_html("br"))
            return false;
        auto const block_in_flow = [](css::GeneratedBox const* box) {
            return box && !is_contents(box->style) && !box->style.out_of_flow() && !is_floating(box->style)
                && is_block_level(box->style);
        };
        return block_in_flow(before_of(&style)) || block_in_flow(after_of(&style))
            || contains_block_descendant(element);
    }

    // Whether a float lives anywhere inside the element: an empty box that
    // holds one still places it, so the margins after that box must not
    // reach past it and carry the float along.
    bool contains_float(dom::Element const& element) const
    {
        for (dom::Node const* child : dom::flat_children(element)) {
            if (!child->is_element())
                continue;
            auto const& child_element = static_cast<dom::Element const&>(*child);
            ComputedStyle const* child_style = style_of(child_element);
            if (!child_style || child_style->display == Display::None)
                continue;
            if (is_contents(*child_style)) {
                css::GeneratedBox const* const own_before = before_of(child_style);
                css::GeneratedBox const* const own_after = after_of(child_style);
                if ((own_before && is_floating(own_before->style)) || (own_after && is_floating(own_after->style))
                    || contains_float(child_element))
                    return true;
                continue;
            }
            if (is_floating(*child_style) || contains_float(child_element))
                return true;
        }
        return false;
    }

    // The margins that reach through a box's top edge from inside it: its
    // first in-flow block child's top margin joined with what reaches
    // through that child, and, while a child is empty and collapses
    // through, its bottom margin and the next child's margins in turn.
    // Inline content first means nothing reaches through; a cleared child
    // keeps its margin inside, and an empty box holding a float ends the
    // walk after its top margin.
    float collapsed_through_top(dom::Element const& element, ComputedStyle const& style,
        float containing_width) const
    {
        if (!top_edge_collapses(element, style, containing_width, {}))
            return 0;
        float const inner_width = content_width_of(style, containing_width);
        float margin = 0;
        // A block-level ::before is the first thing in the flow, and its
        // top margin comes through like a first child's; a block-level
        // ::after is reached when nothing in the flow comes before it.
        auto const generated_block = [](css::GeneratedBox const* box) {
            return box && is_block_level(box->style) && !is_floating(box->style) && !box->style.out_of_flow()
                && box->style.clear == css::Clear::None;
        };
        if (css::GeneratedBox const* const before = before_of(&style)) {
            if (generated_block(before))
                margin = resolve(before->style.margin_top, inner_width);
            if (!is_contents(before->style) && !is_floating(before->style) && !before->style.out_of_flow())
                return margin;
        }
        for (dom::Node const* child : box_children(element)) {
            if (hidden_by_details(*child))
                continue;
            if (child->is_text()) {
                if (!is_blank(static_cast<dom::Text const*>(child)->data))
                    return margin;
                continue;
            }
            if (!child->is_element())
                continue;
            auto const& child_element = static_cast<dom::Element const&>(*child);
            ComputedStyle const* child_style = style_of(child_element);
            if (!child_style || child_style->display == Display::None || is_floating(*child_style)
                || child_style->out_of_flow())
                continue;
            if (is_phantom_inline(child_element, *child_style))
                continue;
            if (!is_block_level(*child_style) || child_style->clear != css::Clear::None)
                return margin;
            margin = collapse_margins(margin,
                collapse_margins(resolve(child_style->margin_top, inner_width),
                    collapsed_through_top(child_element, *child_style, inner_width)));
            if (!is_empty_block(child_element, *child_style, inner_width) || contains_float(child_element))
                return margin;
            margin = collapse_margins(margin, resolve(child_style->margin_bottom, inner_width));
        }
        if (css::GeneratedBox const* const after = after_of(&style); generated_block(after))
            margin = collapse_margins(margin, resolve(after->style.margin_top, inner_width));
        return margin;
    }

    // --- Block layout ---------------------------------------------------------

    // Lays out `element` with its border box starting at (x, y) given the
    // containing block's content width. Returns the fragment; the caller
    // advances by margins itself (margin collapsing lives there).
    // `floats` is the formatting context the box sits in; a box that forms
    // its own gives its children a fresh one. `options` carry what a float
    // or a flex item has settled already (see BlockOptions).
    // The content of a box that reads at right angles to the flow around
    // it. What its lines have room for is this box's own extent along the
    // outer block axis — its content height, where the outer flow is
    // horizontal — and where that is not settled the specification names a
    // fallback rather than leaving it circular: the initial containing
    // block's size in the inner inline axis, which the content shrinks to
    // fit within (§7.3). The box's extent along the outer inline axis is
    // whatever the content's own lines stack up to, and overflows the box
    // when the two disagree, as it does in every engine.
    // How much room the lines of an orthogonal box have. Its own extent
    // along the outer block axis settles it where that is written; where it
    // is not, the room is indefinite and the specification names a fallback
    // rather than leaving it circular — the initial containing block's size
    // in this box's inline axis — which the content then shrinks to fit
    // within. Read with the inner frame already in force.
    float orthogonal_inline_size(dom::Element const& element, ComputedStyle const& inner_style,
        css::WritingMode inner_mode, std::optional<float> const& own_height) const
    {
        if (own_height)
            return *own_height;
        float const fallback = css::is_vertical(inner_mode) ? viewport_block : viewport_inline;
        float const edges = resolve(inner_style.margin_left, fallback)
            + resolve(inner_style.margin_right, fallback) + resolve(inner_style.padding_left, fallback)
            + resolve(inner_style.padding_right, fallback) + inner_style.border_left.width
            + inner_style.border_right.width;
        float const available = std::max(0.0f, fallback - edges);
        Intrinsic const measure = intrinsic_widths(element, inner_style);
        return std::min(std::max(measure.min, available), measure.max);
    }

    // What such a box's content stacks up to along the outer inline axis:
    // its own block size, which an auto value takes from the content and
    // not from the room its container has. Measured by laying the content
    // out, which the real pass does over again — the boxes are rare enough
    // that a second pass costs less than threading the answer out.
    float orthogonal_block_extent(dom::Element const& element, css::WritingMode inner_mode,
        std::optional<float> const& own_height, int list_depth) const
    {
        MeasuringHeight const laying_out(measuring_height, std::nullopt);
        css::WritingMode const outer_mode = frame_mode;
        frame_mode = inner_mode;
        ComputedStyle const* const inner_style = style_of(element);
        float const inline_size
            = orthogonal_inline_size(element, *inner_style, inner_mode, own_height);
        Box scratch;
        FloatContext scratch_floats;
        float extent;
        // What is out of the flow in there is recorded by the real pass,
        // into the list of the box that holds it. A record made by this
        // measurement would go to whichever list is open around the box
        // and stay there, and the box would be placed a second time: the
        // measurement's records are collected apart and dropped.
        absolute_stack.emplace_back();
        absolute_holds_fixed.push_back(1);
        if (is_flex_container(*inner_style)) {
            extent = layout_flex(element, *inner_style, 0, 0, inline_size, scratch, list_depth,
                std::nullopt);
        } else if (is_grid_container(*inner_style)) {
            extent = layout_grid(element, *inner_style, 0, 0, inline_size, scratch, list_depth,
                std::nullopt);
        } else {
            extent = layout_children(element, *inner_style, 0, 0, inline_size, scratch, list_depth,
                scratch_floats, false, false, std::nullopt);
        }
        absolute_stack.pop_back();
        absolute_holds_fixed.pop_back();
        if (std::optional<float> const lowest = scratch_floats.lowest_bottom())
            extent = std::max(extent, *lowest);
        frame_mode = outer_mode;
        return extent;
    }

    float layout_orthogonal(dom::Element const& element, css::WritingMode inner_mode,
        float content_x, float content_y, float content_width,
        std::optional<float> const& own_height, Box& fragment, int list_depth,
        bool is_containing_block, bool width_is_definite = false) const
    {
        css::WritingMode const outer_mode = frame_mode;
        frame_mode = inner_mode;
        unsigned const serial_before_children = next_serial;
        ComputedStyle const* const inner_style = style_of(element);
        // Two vertical modes are parallel, not orthogonal (css-writing-modes-4
        // §7.3): the box's lines run the length its own width gives them,
        // and only the directions inside it differ.
        bool const parallel = css::is_vertical(inner_mode) == css::is_vertical(outer_mode);
        float const inner_inline
            = parallel ? content_width : orthogonal_inline_size(element, *inner_style, inner_mode, own_height);
        Box inner;
        inner.element = fragment.element;
        inner.style = inner_style;
        FloatContext inner_floats;
        float inner_block;
        // The box's own block size where it is definite, which its tracks
        // fill and its children's percentages measure: its height where the
        // two modes are parallel, and its width out there where they cross,
        // when that was not made of the content.
        std::optional<float> const inner_definite
            = parallel ? own_height : width_is_definite ? std::optional(content_width) : std::nullopt;
        if (is_flex_container(*inner_style)) {
            inner_block = layout_flex(element, *inner_style, 0, 0, inner_inline, inner, list_depth,
                std::nullopt);
            give_static_areas(element, serial_before_children, 0, 0, inner_inline, content_width, *inner_style);
        } else if (is_grid_container(*inner_style)) {
            inner_block = layout_grid(element, *inner_style, 0, 0, inner_inline, inner, list_depth,
                parallel ? std::nullopt : inner_definite);
            // Its block size is the box's width out there, settled already.
            give_static_areas(element, serial_before_children, 0, 0, inner_inline, content_width, *inner_style);
        } else {
            inner_block = layout_children(element, *inner_style, 0, 0, inner_inline, inner, list_depth,
                inner_floats, false, false, inner_definite);
        }
        if (std::optional<float> const lowest = inner_floats.lowest_bottom())
            inner.height = std::max(inner_block, *lowest);
        else
            inner.height = inner_block;
        inner.width = inner_inline;
        // A box out of the flow inside this one is placed against this
        // box's padding box and by the rules of THIS box's writing mode, so
        // it is placed here, while the frame still holds, and not outside
        // where its static position would name the other axis.
        if (is_containing_block && !absolute_stack.empty() && !absolute_stack.back().empty()) {
            std::vector<OutOfFlow> const boxes = std::move(absolute_stack.back());
            absolute_stack.back().clear();
            // The padding box, so the padding counts and the border does not.
            float const start = resolve(inner_style->padding_left, inner_inline);
            float const end = resolve(inner_style->padding_right, inner_inline);
            float const before = resolve(inner_style->padding_top, inner_inline);
            float const after = resolve(inner_style->padding_bottom, inner_inline);
            place_out_of_flow(boxes, -start, -before, inner_inline + start + end,
                content_width + before + after, inner, list_depth,
                inner_style->direction == css::Direction::Rtl);
        }
        frame_mode = outer_mode;
        if (parallel) {
            // Out into a parallel frame: a quarter turn onto the page and a
            // quarter turn from it into the frame around, which together
            // keep each axis and flip the ones that run the other way.
            Axes const in = axes_of(inner_mode);
            Axes const page = axes_of(css::WritingMode::HorizontalTb);
            Axes const out = axes_of(outer_mode);
            ToPage onto;
            onto.destination = css::WritingMode::HorizontalTb;
            onto.flip_block = in.block_x * page.inline_x + in.block_y * page.inline_y < 0;
            onto.flip_inline = in.inline_x * page.block_x + in.inline_y * page.block_y < 0;
            // Flipped across the box's own block size, where it has one.
            float const block_extent = own_height.value_or(inner.height);
            onto.block_edge = onto.flip_block ? block_extent : 0.0f;
            onto.inline_edge = onto.flip_inline ? inner_inline : 0.0f;
            to_page(inner, onto);
            turn_recorded(serial_before_children, onto);
            ToPage into;
            into.destination = outer_mode;
            into.flip_block = page.block_x * out.inline_x + page.block_y * out.inline_y < 0;
            into.flip_inline = page.inline_x * out.block_x + page.inline_y * out.block_y < 0;
            into.block_edge = into.flip_block ? content_x + content_width : content_x;
            into.inline_edge = into.flip_inline ? content_y + block_extent : content_y;
            to_page(inner, into);
            turn_recorded(serial_before_children, into);
            for (BoxLink& child : inner.children.links())
                fragment.children.push_back(std::move(child));
            for (TextRun& run : inner.runs)
                fragment.runs.push_back(std::move(run));
            return inner.height;
        }
        // Out into the frame around it: the inner block axis is read off
        // the outer inline axis and the inner inline axis off the outer
        // block one, each with the sign the two modes' axes give it.
        Axes const in = axes_of(inner_mode);
        Axes const out = axes_of(outer_mode);
        ToPage turn;
        turn.destination = outer_mode;
        turn.flip_block = in.block_x * out.inline_x + in.block_y * out.inline_y < 0;
        turn.flip_inline = in.inline_x * out.block_x + in.inline_y * out.block_y < 0;
        turn.block_edge = turn.flip_block ? content_x + content_width : content_x;
        turn.inline_edge = turn.flip_inline ? content_y + inner_inline : content_y;
        to_page(inner, turn);
        turn_recorded(serial_before_children, turn);
        for (BoxLink& child : inner.children.links())
            fragment.children.push_back(std::move(child));
        for (TextRun& run : inner.runs)
            fragment.runs.push_back(std::move(run));
        return inner_inline;
    }

    // A line clamp's cut (css-overflow-4 §6), once its box's content is laid
    // out and a line came after the last one kept: the content ends at the
    // bottom of that line — wherever the line has moved since it was made —
    // and the line ends in an ellipsis, its own text giving up characters
    // until the ellipsis fits inside the box; the standard property also
    // discards what came after (continue: discard). Returns the content
    // height.
    float cut_clamped_lines(Box& box, LineClamp const& clamp, ComputedStyle const& style, float content_x,
        float content_y, float content_width, float content_height) const
    {
        std::vector<TextRun*> kept;
        auto const gather = [&kept, &clamp](auto const& self, Box& fragment) -> void {
            for (TextRun& run : fragment.runs) {
                if (run.line == clamp.cut_line)
                    kept.push_back(&run);
            }
            for (BoxLink& child : fragment.children.links())
                self(self, child.edit());
        };
        gather(gather, box);
        float const moved = !kept.empty() && clamp.cut_baseline ? kept.front()->baseline_y - *clamp.cut_baseline : 0.0f;
        float const cut = clamp.cut_bottom + moved;
        // The ellipsis, after the run that ends the line: the last along the
        // line's own direction, on a horizontal line.
        bool const rtl = style.direction == css::Direction::Rtl;
        TextRun* end = nullptr;
        for (TextRun* run : kept) {
            if (run->swapped || run->mode != css::WritingMode::HorizontalTb || !run->style)
                continue;
            if (!end || (rtl ? run->x < end->x : run->x + run->width > end->x + end->width))
                end = run;
        }
        if (end) {
            std::u32string const ellipsis = U"…";
            float const ellipsis_width = measure(*end->style, ellipsis);
            float const right = content_x + content_width;
            auto const overflows = [&] {
                return rtl ? end->x - ellipsis_width < content_x - 0.01f
                           : end->x + end->width + ellipsis_width > right + 0.01f;
            };
            // Cut a cluster at a time, the rest shaped again as drawn.
            while (!end->text.empty() && (overflows() || end->text.back() == U' ')) {
                float const before = end->width;
                std::size_t keep = end->text.size() - 1;
                while (keep > 0 && !run_cut_allowed(*end, keep))
                    --keep;
                end->text.resize(keep);
                end->shaped = nullptr;
                end->width = shaped_of(*end)->width;
                if (rtl)
                    end->x += before - end->width;
            }
            end->shaped = nullptr;
            if (rtl) {
                end->text.insert(end->text.begin(), ellipsis.begin(), ellipsis.end());
                end->x -= ellipsis_width;
            } else {
                end->text += ellipsis;
            }
            end->width += ellipsis_width;
        }
        if (!style.line_clamp_webkit) {
            // What stands after the cut goes; a box the cut falls inside ends
            // at it, as the clamping box does; and a box out of the flow
            // stays with the box it is placed against, wherever it reaches.
            auto const discard = [&clamp, cut](auto const& self, Box& fragment) -> void {
                std::erase_if(fragment.runs, [&clamp](TextRun const& run) { return run.line > clamp.cut_line; });
                std::erase_if(fragment.children.links(),
                    [cut](BoxLink const& child) { return !child->out_of_flow && child->y >= cut - 0.01f; });
                for (BoxLink& link : fragment.children.links()) {
                    if (link->out_of_flow)
                        continue;
                    Box& child = link.edit();
                    if (!child.floating && child.y + child.height > cut)
                        child.height = std::max(0.0f, cut - child.y);
                    self(self, child);
                }
            };
            discard(discard, box);
        }
        return std::min(content_height, std::max(0.0f, cut - content_y));
    }

    // text-overflow: ellipsis (css-overflow-3 §7.1) takes effect on a block
    // container that clips along its lines. Layout cuts nothing for it: a
    // line's words stay whole, and the painter ends the line in an ellipsis
    // where it runs out (`Fragment::elision`).
    static bool ends_lines_in_ellipsis(ComputedStyle const& style)
    {
        return style.text_overflow_ellipsis && style.overflow_x != css::Overflow::Visible;
    }

    // Whether the reader is editing in or around a box: the focus is on an
    // editable element that holds the box or is held by it. Such a box
    // clips its lines and shows no ellipsis (css-overflow-3 §7.2), so what
    // is being typed is what is seen.
    static bool being_edited(dom::Element const& element)
    {
        dom::Element const* const focused = element.document().focused();
        if (!focused || !dom::forms::editing_host_editable(*focused))
            return false;
        if (element.document().holds_focus(element))
            return true;
        for (dom::Node const* node = &element; node; node = node->style_parent()) {
            if (node == focused)
                return true;
        }
        return false;
    }

    // A box that forms its own formatting context (a flex or grid item, a
    // box measured for one, a block formatting context root), or a block in
    // the flow of one that holds no floats, laid out again
    // with the same
    // inputs is the one laid out before, moved: flex and grid lay an item
    // out to measure it and again where it goes, nested containers once per
    // level. Not kept: a box that holds or records an out-of-flow box, or
    // one laid out in a turned frame,
    // under a multi-column spanner, in a clamp's lines or a closed details.
    Box layout_block(dom::Element const& element, ComputedStyle const& style, float x,
        float y, float containing_width, int list_depth, FloatContext& floats,
        BlockOptions const& options = {}) const
    {
        // (A box of its own formatting context keeps its lines from any clamp
        // around it — it enters a barrier of its own — so only a clamp
        // counting lines right where it stands is a reason not to.)
        bool const in_clamp = !line_clamps.empty() && !line_clamps.back().barrier;
        // A picture or a control is one box, laid out at once; its size reads
        // more than these keys hold (its natural size against a ratio).
        if (shows_replaced(element) || drawn_whole(element))
            return lay_out_block(element, style, x, y, containing_width, list_depth, floats, options);
        // A box that establishes its own block formatting context keeps the
        // floats and margins around it out of what it holds, as a flex or
        // grid item does: what it lays out is its own.
        bool const independent = options.own_context || establishes_bfc(style);
        // A block in the flow of its parent's formatting context lays out
        // the same moved anywhere when no float stands in that context and
        // none comes from inside it: the margins it collapses with its
        // children are decided by its element, style and options, and the
        // floats are all that reaches in from around it (as Blink keys a
        // result on the exclusion space it was laid out in).
        bool const in_flow_alone = !independent && floats.floats.empty()
            && (style.display == Display::Block || style.display == Display::ListItem);
        bool const keepable = independent || in_flow_alone;
        if (!keep_boxes || !keepable || frame_mode != css::WritingMode::HorizontalTb || spanner_sink || details_shown
            || in_clamp) {
            if (keepable && keep_boxes)
                ++t_census.why[in_clamp ? 0 : spanner_sink ? 1 : details_shown ? 2 : 3];
            return lay_out_block(element, style, x, y, containing_width, list_depth, floats, options);
        }
        BoxKey key { &element, &style, containing_width, list_depth, options };
        // The same inputs in this same layout: the same box, a percentage
        // height inside it included (its base is in the key or the box's
        // own); from an earlier layout, only one that read no percentage.
        auto const this_layout = boxes_kept.find(key);
        if (this_layout != boxes_kept.end() && !this_layout->second.heights.beyond) {
            ++t_census.boxes_kept;
            return taken_again(this_layout->second, x, y);
        }
        if (KeptBox const* const found = kept_box(key); found && !found->heights.percent) {
            ++t_census.boxes_kept;
            return taken_again(*found, x, y);
        }
        // Laid out at a height given now, where it was measured with none:
        // the same boxes when the height given is the one it took and
        // nothing in it reads a height as a percentage of its containing
        // block's (as Blink reuses a result whose block size comes out the
        // same unless a descendant depends on a percentage block size).
        if (options.content_height && !options.height_is_minimum) {
            BlockOptions measured = options;
            measured.content_height.reset();
            measured.containing_height.reset();
            measured.stretched_height = false;
            if (KeptBox const* const found = kept_box(BoxKey { &element, &style, containing_width, list_depth, measured });
                found && !found->heights.percent && !found->heights.shared) {
                float const vertical_edges = resolve(style.padding_top, containing_width) + resolve(style.padding_bottom, containing_width)
                    + style.border_top.width + style.border_bottom.width;
                if (std::fabs(found->fragment.height - vertical_edges - *options.content_height) < 0.01f) {
                    ++t_census.boxes_kept;
                    return taken_again(*found, x, y);
                }
            }
        }
        std::size_t const depth = absolute_stack.size();
        std::size_t const owned_from = owned_styles.size();
        std::size_t recorded = 0;
        for (std::vector<OutOfFlow> const& list : absolute_stack)
            recorded += list.size();
        unsigned const anchored_before = anchored_placed;
        Box made = lay_out_block(element, style, x, y, containing_width, list_depth, floats, options);
        std::size_t recorded_after = 0;
        for (std::vector<OutOfFlow> const& list : absolute_stack)
            recorded_after += list.size();
        bool holds = false;
        if (absolute_stack.size() == depth && recorded_after == recorded && (independent || floats.floats.empty())
            && anchored_placed == anchored_before && !positions_out_of_flow(element, holds)) {
            HeightsRead heights = heights_read(made);
            // Placed inside it, its out-of-flow boxes are where the layout
            // that kept it put them: not a measurement's for a height given.
            heights.shared = heights.shared || holds;
            // (Boxes taken again in it, measured and placed, gave their
            // styles each time: each is held once.)
            std::vector<std::shared_ptr<ComputedStyle const>> owned(owned_styles.begin() + static_cast<std::ptrdiff_t>(owned_from), owned_styles.end());
            std::sort(owned.begin(), owned.end());
            owned.erase(std::unique(owned.begin(), owned.end()), owned.end());
            boxes_kept.emplace(std::move(key), KeptBox { made, x, y, heights, clock, std::move(owned) });
        } else {
            ++t_census.why[4];
        }
        ++t_census.why[5];
        return made;
    }

    // A box laid out before, moved to where it goes now. The styles made for
    // it are this layout's too from here on, and the box's around it: its
    // fragments point at them, and what kept it may let go of it first.
    Box taken_again(KeptBox const& kept, float x, float y) const
    {
        owned_styles.insert(owned_styles.end(), kept.owned.begin(), kept.owned.end());
        Box moved = kept.fragment;
        shift_fragment(moved, x - kept.x, y - kept.y);
        return moved;
    }

    // The box laid out with these inputs before: in this layout, else in an
    // earlier one of the page when nothing in the element has been marked
    // since (its own change, its children's, any descendant's).
    KeptBox const* kept_box(BoxKey const& key) const
    {
        if (auto const found = boxes_kept.find(key); found != boxes_kept.end())
            return &found->second;
        if (!earlier_boxes)
            return nullptr;
        auto const found = earlier_boxes->boxes.find(key);
        if (found == earlier_boxes->boxes.end())
            return nullptr;
        if (marked_since(*key.element, found->second.stamp))
            return nullptr;
        return &found->second;
    }

    // Whether anything in the element has been marked since a style clock:
    // its own change, its children's, any descendant's, an animation's.
    static bool marked_since(dom::Element const& element, std::uint32_t stamp)
    {
        dom::Node::StyleMarks const& marks = element.style_marks();
        return marks.self >= stamp || marks.children >= stamp || marks.subtree >= stamp || marks.descendants >= stamp
            || marks.animated >= stamp;
    }

    // Whether what the element measures reads what changes apart from its
    // styles and marks: a control's state, a remembered size, what
    // content-visibility skips — anywhere in it.
    bool volatile_inside(dom::Element const& element) const
    {
        if (auto const found = volatile_kept.find(&element); found != volatile_kept.end())
            return found->second;
        bool found_volatile = is_control(element) || shows_replaced(element);
        if (!found_volatile) {
            if (ComputedStyle const* const s = style_of(element))
                found_volatile = s->contain_intrinsic_width.automatic || s->contain_intrinsic_height.automatic
                    || s->content_visibility != ComputedStyle::ContentVisibility::Visible
                    // Placed by an anchor elsewhere in the page.
                    || (s->out_of_flow() && (s->anchor || reads_anchor(*s)));
        }
        for (dom::Node const* child : dom::flat_children(element)) {
            if (found_volatile)
                break;
            if (child->is_element())
                found_volatile = volatile_inside(static_cast<dom::Element const&>(*child));
        }
        volatile_kept.emplace(&element, found_volatile);
        return found_volatile;
    }

    // Whether an element is or holds an object, an embed or a frame: what
    // the page's embedded states decide for them, apart from the tree.
    bool embeds_inside(dom::Element const& element) const
    {
        if (auto const found = embeds_kept.find(&element); found != embeds_kept.end())
            return found->second;
        bool found_embed = element.is_html("object") || element.is_html("embed") || element.is_html("iframe")
            || element.is_html("frame") || element.is_html("frameset");
        for (dom::Node const* child : dom::flat_children(element)) {
            if (found_embed)
                break;
            if (child->is_element())
                found_embed = embeds_inside(static_cast<dom::Element const&>(*child));
        }
        embeds_kept.emplace(&element, found_embed);
        return found_embed;
    }

    // Whether an element has an absolute or fixed element in it whose
    // containing block lies outside it: that one is placed by a box around
    // it, from what the layouts of this one record, which differs with how
    // they were asked for. One whose containing block is the element or a
    // box inside it is placed inside, with the rest. `holds` says whether
    // there is any out-of-flow element in it at all.
    bool positions_out_of_flow(dom::Element const& element, bool& holds) const
    {
        ComputedStyle const* const own = style_of(element);
        std::uint8_t const below = out_of_flow_below(element);
        holds = (below & oof_holds) != 0;
        return (!(own && own->contains_absolute()) && (below & oof_absolute_escapes))
            || (!(own && own->contains_fixed()) && (below & oof_fixed_escapes));
    }
    // What is out of flow below an element, as bits, worked out once per
    // element in a layout (the styles hold still through one): whether an
    // absolute, or a fixed, element in it has no element between the two
    // that would contain it, and whether there is any out-of-flow element
    // in it at all.
    static constexpr std::uint8_t oof_absolute_escapes = 1;
    static constexpr std::uint8_t oof_fixed_escapes = 2;
    static constexpr std::uint8_t oof_holds = 4;
    std::uint8_t out_of_flow_below(dom::Element const& element) const
    {
        if (auto const found = out_of_flow_kept.find(&element); found != out_of_flow_kept.end())
            return found->second;
        std::uint8_t bits = 0;
        for (dom::Node const* child : dom::flat_children(element)) {
            if (!child->is_element())
                continue;
            auto const& inner = static_cast<dom::Element const&>(*child);
            ComputedStyle const* const inner_style = style_of(inner);
            if (inner_style && inner_style->out_of_flow()) {
                bits |= oof_holds;
                bits |= inner_style->position == css::Position::Fixed ? oof_fixed_escapes : oof_absolute_escapes;
            }
            std::uint8_t const inner_bits = out_of_flow_below(inner);
            bits |= inner_bits & oof_holds;
            if ((inner_bits & oof_absolute_escapes) && !(inner_style && inner_style->contains_absolute()))
                bits |= oof_absolute_escapes;
            if ((inner_bits & oof_fixed_escapes) && !(inner_style && inner_style->contains_fixed()))
                bits |= oof_fixed_escapes;
        }
        out_of_flow_kept.emplace(&element, bits);
        return bits;
    }

    // Whether anything in a laid-out box sizes itself, or places itself, by
    // a percentage of its containing block's height — or is a flex or grid
    // container, a table or columns, which share out a definite height
    // among what they hold (a column flex box's items grow into it).
    // What a box and everything in it reads from beyond its keys, as bits:
    // worked out once for each shared box and kept on it (Box::reads), so
    // keeping nested boxes does not walk each subtree again at every level.
    static constexpr std::uint8_t reads_percent = 1;
    static constexpr std::uint8_t reads_shared = 2;
    static constexpr std::uint8_t reads_beyond = 4;
    static std::uint8_t reads_of(Box const& at)
    {
        auto const percent = [](LengthPercent const& length) {
            return length.has_percent();
        };
        std::uint8_t reads = 0;
        // A control's box reads its state, kept apart from the styles:
        // not kept. A picture is kept with what holds it — the window
        // drops the element when its picture comes or changes — save an
        // <svg> sized by a percentage in its attributes.
        if (at.control)
            return reads_percent | reads_beyond;
        if (at.image && at.element && at.element->is_svg("svg")) {
            for (char const* name : { "width", "height" }) {
                if (dom::Attr const* const size = at.element->find_attribute(name); size && size->value.find('%') != std::string::npos) {
                    reads |= reads_percent;
                    reads |= reads_beyond;
                }
            }
        }
        if (at.style && at.element) {
            ComputedStyle const& s = *at.style;
            // A grid's tracks reach into its subgrids, laid out with the
            // tracks of the grid around them: read from more than the keys.
            // A last remembered size (contain-intrinsic-size: auto) and
            // what content-visibility skips are kept with the element,
            // apart from its styles: read from more than the keys too.
            if (percent(s.height) || percent(s.min_height) || percent(s.max_height) || percent(s.flex_basis)
                || (s.positioned() && (percent(s.top) || percent(s.bottom))) || is_grid_container(s)
                || s.contain_intrinsic_width.automatic || s.contain_intrinsic_height.automatic
                || s.content_visibility != ComputedStyle::ContentVisibility::Visible)
                reads |= reads_percent;
            if (is_grid_container(s) || s.contain_intrinsic_width.automatic || s.contain_intrinsic_height.automatic
                || s.content_visibility != ComputedStyle::ContentVisibility::Visible)
                reads |= reads_beyond;
            if (is_flex_container(s) || is_table_display(s.display) || s.multicol())
                reads |= reads_shared;
        }
        for (BoxList const* list : { &at.children, &at.skipped }) {
            for (BoxLink const& child : list->links()) {
                if (reads & reads_beyond)
                    return reads;
                Box const& node = child.laid();
                if (!(node.reads & Box::reads_known))
                    node.reads = static_cast<std::uint8_t>(reads_of(node) | Box::reads_known);
                reads |= static_cast<std::uint8_t>(node.reads & ~Box::reads_known);
            }
        }
        return reads;
    }
    static HeightsRead heights_read(Box const& box)
    {
        std::uint8_t const reads = reads_of(box);
        return HeightsRead { (reads & reads_percent) != 0, (reads & reads_shared) != 0, (reads & reads_beyond) != 0 };
    }

    Box lay_out_block(dom::Element const& element, ComputedStyle const& style, float x,
        float y, float containing_width, int list_depth, FloatContext& floats,
        BlockOptions const& options = {}) const
    {
        ++t_census.blocks;
        if (layout_traced()) {
            auto& tally = t_census.per_element[&element];
            ++tally.first;
            tally.second += options.own_context ? 1 : 0;
        }
        MeasuringHeight const laying_out(measuring_height, std::nullopt);
        // A generated box named by its style: laid out from its text.
        if (css::GeneratedBox const* const box = generated_box_of(element, style))
            return layout_generated_block(*box, element, x, y, containing_width, floats,
                options.content_width, options.content_height, options.containing_height);
        // A <button> is no table whatever its display says (HTML §15.5.2):
        // an inline-table one lays out as an inline-block, a table as a block.
        if (is_table_display(style.display) && !lays_out_contents(element)) {
            std::vector<dom::Node const*> const children(dom::flat_children(element).begin(), dom::flat_children(element).end());
            return layout_table(&element, &element, children, style, x, y, containing_width, list_depth, floats,
                options);
        }

        Box fragment;
        fragment.element = &element;
        fragment.style = &style;
        // A box with opacity below one paints as one unit: a stacking
        // context whose positioned descendants stay inside it.
        fragment.stacking_context = style.effects_stack();

        // A positioned box, or a transformed one, is the containing block
        // of the absolutely positioned boxes inside it: they collect here
        // and are placed once this box's padding box is known.
        bool const containing_block = style.contains_absolute();
        if (containing_block) {
            absolute_stack.emplace_back();
            absolute_holds_fixed.push_back(style.contains_fixed() ? 1 : 0);
        }
        struct PopOnExit {
            std::vector<std::vector<OutOfFlow>>& stack;
            std::vector<char>& holds_fixed;
            bool active;
            std::vector<OutOfFlow> taken;
            ~PopOnExit()
            {
                if (active && !stack.empty())
                    stack.pop_back();
                if (active && !holds_fixed.empty())
                    holds_fixed.pop_back();
            }
        } pop { absolute_stack, absolute_holds_fixed, containing_block, {} };

        float const margin_left = resolve(style.margin_left, containing_width);
        float const margin_right = resolve(style.margin_right, containing_width);
        float const padding_left = resolve(style.padding_left, containing_width);
        float const padding_right = resolve(style.padding_right, containing_width);
        float const padding_top = resolve(style.padding_top, containing_width);
        float const padding_bottom = resolve(style.padding_bottom, containing_width);
        float const border_left = style.border_left.width;
        float const border_right = style.border_right.width;
        float const border_top = style.border_top.width;
        float const border_bottom = style.border_bottom.width;

        float const horizontal_edges = padding_left + padding_right + border_left + border_right;
        // A box that reads at right angles to the flow around it meets that
        // flow with its own BLOCK size, and an auto block size is the size
        // of the content — never the room the container has, which is what
        // an auto inline size would take.
        std::optional<float> orthogonal_width;
        css::WritingMode const own_writing_mode = physical(&style)->writing_mode;
        // justify-self: stretch fills the containing block across, which
        // for a box at right angles to it settles its block size.
        bool const stretched_by_self = is_block_level(style) && !options.zero_auto_margins
            && (style.justify_self_word.keyword == css::AlignmentKeyword::Auto ? options.containing_justify_items.keyword
                                                                              : style.justify_self_word.keyword)
                == css::AlignmentKeyword::Stretch;
        if (own_writing_mode != frame_mode && !options.content_width && style.width.is_auto()
            && !style.width.is_content_size() && !shows_replaced(element) && !stretched_by_self) {
            float const down_edges = padding_top + padding_bottom + border_top + border_bottom;
            orthogonal_width = orthogonal_block_extent(element, own_writing_mode,
                options.content_height ? options.content_height
                                       : definite_height_of(style, options.containing_height, down_edges),
                list_depth);
        }
        float border_box_width;
        float extra_left = margin_left;
        std::optional<BlockPlace> const placed_by_self = block_place(style, options);
        if (options.content_width) {
            // Settled by a float's shrink-to-fit or a flex line.
            border_box_width = *options.content_width + horizontal_edges;
        } else if (style.width.is_content_size()) {
            // A block sized from its own content: it no longer fills the
            // room it is given, so auto margins centre it as a definite
            // width does (css-sizing-3 §5.1).
            Intrinsic const intrinsic = intrinsic_widths(element, style);
            float const available = std::max(0.0f,
                containing_width - margin_left - margin_right - horizontal_edges);
            border_box_width = clamp_content_bounds(style,
                                   clamp_width(style,
                                       content_size_of(style.width, intrinsic.min, intrinsic.max, available),
                                       containing_width, horizontal_edges),
                                   intrinsic, available)
                + horizontal_edges;
        } else if (orthogonal_width) {
            border_box_width
                = clamp_width(style, *orthogonal_width, containing_width, horizontal_edges)
                + horizontal_edges;
        } else if (style.width.is_auto() && (lays_out_contents(element) || (placed_by_self && !shows_replaced(element)))) {
            // A button's auto width is the fit-content width even when it
            // is block-level (HTML §15.5.2), so auto margins can center it;
            // so is that of a block its justify-self places (css-align-3 §6.1.1).
            Intrinsic const intrinsic = intrinsic_widths(element, style);
            float const available = std::max(0.0f,
                containing_width - margin_left - margin_right - horizontal_edges);
            border_box_width = clamp_content_bounds(style,
                                   clamp_width(style, std::min(std::max(intrinsic.min, available), intrinsic.max),
                                       containing_width, horizontal_edges),
                                   intrinsic, available)
                + horizontal_edges;
        } else if (style.width.is_auto()) {
            float const available = containing_width - margin_left - margin_right - horizontal_edges;
            border_box_width
                = clamp_width(style, available, containing_width, horizontal_edges) + horizontal_edges;
            // A block-level replaced box's auto width is its own (CSS 2
            // §10.3.4), not the room it is given: what is left over goes to
            // the margins, so auto margins centre it.
            if (shows_replaced(element)) {
                PageImage const image = image_for(element);
                std::optional<ReplacedSize> const size = replaced_size(element, style, image.bitmap.get(), image.density,
                    std::max(0.0f, border_box_width - horizontal_edges), options.containing_height, device_scale,
                    represents_nothing(element), css::is_vertical(frame_mode));
                if (size)
                    border_box_width = size->width + horizontal_edges;
            }
            // A bound written as a content keyword needs the content
            // measured, which is why it is only measured when one is.
            if (has_content_bound(style)) {
                Intrinsic const intrinsic = intrinsic_widths(element, style);
                border_box_width = clamp_content_bounds(style, border_box_width - horizontal_edges,
                                       intrinsic, std::max(0.0f, available))
                    + horizontal_edges;
            }
        } else {
            border_box_width = clamp_width(style,
                                   as_content_size(style, resolve(style.width, containing_width), horizontal_edges),
                                   containing_width, horizontal_edges)
                + horizontal_edges;
        }
        if (border_box_width < 0)
            border_box_width = 0;
        // §10.3.3: the margins, edges and width of a block-level box fill
        // its containing block exactly, so the room the width leaves over
        // goes to the margins. Both auto share it, which centres the box;
        // one auto takes all of it. With neither auto the equation is
        // over-constrained and a margin is ignored and solved for instead
        // — the one at the end the content runs towards, which the
        // CONTAINING block's `direction` names, not the box's own. An auto
        // width leaves nothing over, so it comes through this untouched.
        // A float's and a flex item's auto margins are handled by their own
        // algorithms, and a width handed down by one is already placed.
        if (!options.content_width && !options.zero_auto_margins) {
            float const free = containing_width - border_box_width - margin_left - margin_right;
            bool const auto_left = style.margin_left.is_auto();
            bool const auto_right = style.margin_right.is_auto();
            // There is no room to give away when the box is already wider
            // than its containing block: an auto margin is zero there, and
            // the box overflows the end rather than being pushed off the
            // start. A margin that is ignored and solved for is not an auto
            // margin, and does go negative — that is the overflow.
            float const room = std::max(0.0f, free);
            if (auto_left && auto_right)
                extra_left = margin_left + room / 2.0f;
            else if (auto_left)
                extra_left = margin_left + room;
            else if (!auto_right && placed_by_self)
                // No auto margin took the room: justify-self places the box in it.
                extra_left = margin_left + block_place_offset(*placed_by_self, free, options.containing_rtl);
            else if (!auto_right && options.containing_block_align != 0)
                // <center> and the align attribute: the box as its lines are.
                extra_left = margin_left
                    + (options.containing_block_align == 2 ? room / 2.0f : options.containing_block_align == 3 ? room : 0.0f);
            else if (!auto_right && options.containing_rtl)
                extra_left = margin_left + free;
        }

        fragment.x = x + extra_left;
        fragment.y = y;
        fragment.width = border_box_width;

        float const content_x = fragment.x + border_left + padding_left;
        float const content_width = std::max(0.0f,
            border_box_width - border_left - border_right - padding_left - padding_right);
        float const content_y = fragment.y + border_top + padding_top;

        if (shows_replaced(element)) {
            // A block-level picture (or embedded box): its own size, shrunk
            // to fit, no children. A box without a ratio of its own takes
            // the size a formatting context settled for it (a flex line's
            // item); a picture keeps its ratio and its own size.
            PageImage image = image_for(element);
            // A percentage width is of the containing block; an auto width
            // shrinks to the room this box has.
            std::optional<ReplacedSize> const size = replaced_size(element, style, image.bitmap.get(),
                image.density, style.width.is_auto() ? content_width : containing_width,
                options.containing_height, device_scale, represents_nothing(element), css::is_vertical(frame_mode));
            if (size) {
                bool const settled = !keeps_ratio(element, image.bitmap.get());
                float width = settled ? options.content_width.value_or(size->width) : size->width;
                float height = settled ? options.content_height.value_or(size->height) : size->height;
                // A picture whose written width the caller already resolved
                // against the right base takes it, the ratio following.
                if (!settled && options.content_width && !style.width.is_auto()) {
                    if (size->width > 0 && style.height.is_auto())
                        height = *options.content_width * size->height / size->width;
                    width = *options.content_width;
                }
                // And one whose width is auto, settled narrower than its own
                // by a formatting context — a flex item held to its line's
                // cross size — takes that width, the ratio following unless
                // the height was settled too. (Left to itself a picture wider
                // than its container overflows; this is the container's say.)
                if (!settled && options.content_width && style.width.is_auto() && *options.content_width < width) {
                    if (size->width > 0 && style.height.is_auto() && !options.content_height)
                        height = *options.content_width * size->height / size->width;
                    width = *options.content_width;
                }
                if (!settled && options.content_height && !style.height.is_auto())
                    height = *options.content_height;
                // Stretched by its container's alignment: the stretched side
                // is taken, and an auto side that is not stretched follows the
                // ratio (css-align-3 §6.1, css-grid-2 §6.6).
                if (options.stretched_width && options.content_width) {
                    if (!settled && !options.stretched_height && style.height.is_auto() && size->width > 0)
                        height = *options.content_width * size->height / size->width;
                    width = *options.content_width;
                }
                if (options.stretched_height && options.content_height) {
                    if (!settled && !options.stretched_width && style.width.is_auto() && size->height > 0)
                        width = *options.content_height * size->width / size->height;
                    height = *options.content_height;
                }
                if (style.width.is_auto() || (settled && options.content_width))
                    fragment.width = width + border_left + border_right + padding_left + padding_right;
                fragment.height = height + border_top + border_bottom + padding_top + padding_bottom;
                fragment.image = fitted_picture(element, style, picture_for(element, std::move(image.bitmap), width, height),
                    image.density, content_x, content_y, width, height);
                attach_media_controls(fragment, element, style, content_x, content_y, width, height);
                return fragment;
            }
        }
        if (drawn_whole(element)) {
            // A block-level control: its own box is the whole of it — unless
            // a formatting context settled its size (a control stretched
            // between left and right, or a flex line's item).
            // A written width is of the containing block, as a picture's is.
            ControlSpec spec = control_spec(element, style, style.width.is_auto() ? content_width : containing_width);
            if (options.content_width)
                spec.size.width = *options.content_width + horizontal_edges;
            if (options.content_height)
                spec.size.height = *options.content_height + padding_top + padding_bottom + border_top + border_bottom;
            if (options.content_width)
                fit_control_text(spec, style);
            fragment.width = spec.size.width;
            fragment.height = spec.size.height;
            fill_control(fragment, spec, style);
            return fragment;
        }

        // A box that forms its own block formatting context keeps its floats
        // to itself, and its height reaches around them.
        FloatContext own_floats;
        // A <button> is a formatting context root whatever its display says:
        // its contents stand in a box of their own.
        bool const button = lays_out_contents(element);
        bool const own_context = options.own_context || establishes_bfc(style) || button;
        bool const flex = is_flex_container(style);
        bool const grid = is_grid_container(style);
        // A block container with a line clamp counts the lines of its block
        // formatting context (css-overflow-4 §6); any other box with a
        // formatting context of its own keeps its lines from the clamp
        // around it. In-flow blocks inside pass their lines up.
        bool const clamps = style.line_clamp > 0 && !flex && !grid && !style.multicol();
        struct ClampScope {
            std::vector<LineClamp>* stack = nullptr;
            ~ClampScope()
            {
                if (stack)
                    stack->pop_back();
            }
        } clamp_scope;
        if (clamps || own_context || flex || grid) {
            LineClamp entered;
            entered.barrier = !clamps;
            entered.remaining = clamps ? style.line_clamp : 0;
            line_clamps.push_back(entered);
            clamp_scope.stack = &line_clamps;
        }
        struct SpanBlock {
            std::vector<SpanScope>* scopes = nullptr;
            ~SpanBlock()
            {
                if (scopes && !scopes->empty())
                    --scopes->back().blocked;
            }
        } span_block;
        if (!span_scopes.empty() && style.contains_fixed()) {
            ++span_scopes.back().blocked;
            span_block.scopes = &span_scopes;
        }
        // This box's definite content height, when it has one — settled by
        // its formatting context, written as a length, or a percentage of a
        // definite containing height: the base for its children's percentages.
        float const vertical_edges = padding_top + padding_bottom + border_top + border_bottom;
        std::optional<float> const written_height = options.content_height
            ? options.content_height
            : definite_height_of(style, options.containing_height, vertical_edges);
        // aspect-ratio (css-sizing-4 §5): a box with no height of its own —
        // none written, or a percentage with nothing to be a percentage of —
        // takes it from its width by the ratio: of the content boxes, or of
        // the border boxes under border-box. That height is a definite one:
        // what is inside may be a percentage of it.
        std::optional<float> ratio_height;
        if (!written_height && style.aspect_ratio.ratio > 0 && !options.height_is_minimum) {
            float const edges_across = padding_left + padding_right + border_left + border_right;
            ratio_height = std::max(0.0f,
                sizes_border_box(style) ? (content_width + edges_across) / style.aspect_ratio.ratio - vertical_edges
                                        : content_width / style.aspect_ratio.ratio);
        }
        std::optional<float> const own_height = written_height ? written_height : ratio_height;
        std::optional<float> const children_base = own_height
            ? std::optional<float>(clamp_height(style, *own_height, options.containing_height, vertical_edges))
            : std::nullopt;
        float content_height;
        // A box whose writing mode is not the one around it starts an
        // orthogonal flow (css-writing-modes-4 §7.3). Its own box — the
        // margins, borders, padding and the width and height the flow
        // reads — belongs to the formatting context it sits in, and has
        // been settled above; only what is inside it turns.
        unsigned const serial_before_children = next_serial;
        bool const orthogonal = physical(&style)->writing_mode != frame_mode;
        if (orthogonal) {
            content_height = layout_orthogonal(element, physical(&style)->writing_mode, content_x,
                content_y, content_width, own_height, fragment, list_depth, containing_block, !orthogonal_width.has_value());
        } else if (flex) {
            content_height = layout_flex(element, style, content_x, content_y, content_width, fragment,
                list_depth, children_base);
        } else if (grid) {
            content_height = layout_grid(element, style, content_x, content_y, content_width, fragment,
                list_depth, children_base);
        } else if (style.multicol() && frame_mode == css::WritingMode::HorizontalTb) {
            // The most the columns may be tall: the box's own height, else
            // its max-height.
            float ceiling = std::numeric_limits<float>::infinity();
            if (children_base)
                ceiling = *children_base;
            else if (!style.max_height.is_auto()
                && (style.max_height.kind == LengthPercent::Kind::Px || options.containing_height))
                ceiling = std::max(0.0f,
                    as_content_size(style, resolve(style.max_height, options.containing_height.value_or(0)),
                        vertical_edges));
            content_height = layout_multicol(element, style, content_x, content_y, content_width, fragment,
                list_depth, children_base, ceiling, options.inside_marker);
        } else {
            // text-box-trim (css-inline-3 §6.2): the box's own, and what
            // reaches it from a box around it wherever no border or padding
            // of this one lies between.
            std::uint8_t trim = style.text_box_trim;
            if ((options.trim & 1) && padding_top == 0 && border_top == 0)
                trim |= 1;
            if ((options.trim & 2) && padding_bottom == 0 && border_bottom == 0)
                trim |= 2;
            content_height = layout_children(element, style, content_x, content_y, content_width, fragment,
                list_depth, own_context ? own_floats : floats,
                top_edge_collapses(element, style, containing_width, options),
                bottom_edge_collapses(element, style, containing_width, options), children_base, nullptr,
                false, options.inside_marker, trim);
            if (element.is_html("details") && !element.has_attribute("open"))
                lay_out_closed_details(element, style, content_x, content_y + content_height, content_width,
                    fragment, list_depth);
        }
        // content-visibility: hidden (css-contain-2 §4): the contents are
        // skipped — set aside where only measuring finds them, never to be
        // painted or hit.
        if (style.content_visibility == ComputedStyle::ContentVisibility::Hidden) {
            fragment.skipped = std::move(fragment.children);
            fragment.children.clear();
            if (!fragment.runs.empty()) {
                Box lines;
                lines.x = fragment.x;
                lines.y = fragment.y;
                lines.runs = std::move(fragment.runs);
                fragment.runs.clear();
                fragment.skipped.push_back(std::move(lines));
            }
        }
        if (clamps && line_clamps.back().cut_line != 0 && line_clamps.back().more) {
            content_height = cut_clamped_lines(fragment, line_clamps.back(), style, content_x, content_y, content_width,
                content_height);
            // The line the clamp ends at is the box's last formatted line.
            if ((style.text_box_trim & 2) || ((options.trim & 2) && padding_bottom == 0 && border_bottom == 0))
                content_height -= line_clamps.back().cut_end_room;
        }
        if (ends_lines_in_ellipsis(style) && !flex && !grid && frame_mode == css::WritingMode::HorizontalTb
            && !being_edited(element))
            fragment.elision = Fragment::Elision { content_x, content_x + content_width, &fonts_for(style) };
        // The box's baseline, for an inline-block's sake: its own lines set
        // it; with block children it is the last in-flow child's (a flex or
        // grid container's the first item's).
        if (!fragment.last_baseline) {
            auto const in_flow = [](Box const& child) { return !child.floating && !child.out_of_flow; };
            if (flex || grid) {
                for (Box const& child : fragment.children) {
                    if (in_flow(child) && child.last_baseline) {
                        fragment.last_baseline = child.last_baseline;
                        break;
                    }
                }
            } else {
                for (auto it = fragment.children.rbegin(); it != fragment.children.rend(); ++it) {
                    if (in_flow(*it) && it->last_baseline) {
                        fragment.last_baseline = it->last_baseline;
                        break;
                    }
                }
            }
        }
        // And its first baseline, for a table cell's sake: the first
        // in-flow child's.
        if (!fragment.first_baseline) {
            for (Box const& child : fragment.children) {
                if (!child.floating && !child.out_of_flow && child.first_baseline) {
                    fragment.first_baseline = child.first_baseline;
                    break;
                }
            }
        }

        float used_height = content_height;
        if (own_context) {
            if (std::optional<float> const bottom = own_floats.lowest_bottom())
                used_height = std::max(used_height, *bottom - content_y);
        }
        // What is inside, as align-content moves it: size containment says
        // nothing of where the content is.
        float const content_extent = used_height;
        // Size containment down (css-contain-2 §3.2): an auto height is the
        // empty box's, or contain-intrinsic-height; what is inside overflows.
        // An empty grid's is its tracks', which it sized with no items.
        if (std::optional<float> const contained = contained_height(style, &element);
            contained && (!grid || intrinsic_given(style, &element, false, vertical_frame())))
            used_height = *contained;
        float const natural_height = used_height;
        if (options.content_height) {
            used_height = *options.content_height;
        } else if (options.height_is_minimum) {
            // The written height and minimum are the caller's floor, so the
            // box keeps its content's height; only a maximum still binds.
            if (!style.max_height.is_auto()
                && (style.max_height.kind == LengthPercent::Kind::Px || options.containing_height))
                used_height = std::min(used_height,
                    as_content_size(style,
                        resolve(style.max_height, options.containing_height.value_or(0)), vertical_edges));
            used_height = std::max(0.0f, used_height);
        } else {
            if (std::optional<float> const written
                = definite_height_of(style, options.containing_height, vertical_edges))
                used_height = *written;
            else if (ratio_height) {
                // The ratio's height — but no less than what is inside needs
                // while that may show past the box (the automatic minimum,
                // css-sizing-4 §5.3): a box that clips keeps the ratio.
                bool const clips = style.overflow != css::Overflow::Visible && style.overflow_applies;
                used_height = clips ? *ratio_height : std::max(*ratio_height, used_height);
            }
            used_height = clamp_height(style, used_height, options.containing_height, vertical_edges);
        }
        fragment.height = used_height + border_top + border_bottom + padding_top + padding_bottom;
        // align-content on a block container: its content, the floats and
        // the static positions inside with it, moves as one. A table cell's
        // is the table's to place, once its row is as tall as it will be.
        // A box too tall for the columns it flows in will be cut apart,
        // where the alignment of its content is not defined: it is left
        // as it flowed.
        bool const cut_apart = !span_scopes.empty() && fragment.height > span_scopes.back().column_limit;
        if (!flex && !grid && !button && !orthogonal && !options.height_is_minimum && !cut_apart
            && css::is_block_container_display(style.display)
            && style.align_content_word.keyword != css::AlignmentKeyword::Normal) {
            if (float const shift = block_content_shift(style.align_content_word, used_height - content_extent); shift != 0) {
                float const own_y = fragment.y;
                shift_fragment(fragment, 0, shift);
                fragment.y = own_y;
                shift_recorded(serial_before_children, next_serial, 0, shift);
            }
        }
        if (button)
            finish_button(fragment, element, style, content_y, used_height, natural_height,
                !flex && !grid && physical(&style)->writing_mode == frame_mode);
        if ((grid || flex) && !orthogonal)
            give_static_areas(element, serial_before_children, content_x, content_y, content_x + content_width,
                content_y + used_height, style);
        if (containing_block && !absolute_stack.empty() && !absolute_stack.back().empty()) {
            // The padding box is settled: place what collected inside.
            std::vector<OutOfFlow> const boxes = std::move(absolute_stack.back());
            absolute_stack.back().clear();
            std::size_t const placed_from = fragment.children.size();
            place_out_of_flow(boxes, fragment.x + border_left, fragment.y + border_top,
                std::max(0.0f, fragment.width - border_left - border_right),
                std::max(0.0f, fragment.height - border_top - border_bottom), fragment, list_depth,
                style.direction == css::Direction::Rtl);
            // Skipped contents (content-visibility: hidden) take their boxes
            // out of the flow with them: the box is their containing block,
            // fixed ones too, and they are no more painted than the rest.
            if (style.content_visibility == ComputedStyle::ContentVisibility::Hidden) {
                for (std::size_t i = placed_from; i < fragment.children.size(); ++i)
                    fragment.skipped.push_back(std::move(fragment.children[i]));
                fragment.children.resize(placed_from);
            }
        }
        return fragment;
    }

    // A multi-column container's content (css-multicol-1): laid out once
    // as one column of the column width, then cut into columns of a height
    // that balances them (or that the box's own height gives), the slices
    // moved side by side. A child with column-span: all ends the columns
    // above it and stands across the whole box; the columns after it start
    // below. Returns the content height.
    float layout_multicol(dom::Element const& element, ComputedStyle const& style, float content_x,
        float content_y, float content_width, Box& fragment, int list_depth,
        std::optional<float> definite_height, float ceiling, std::u32string_view inside_marker) const
    {
        // §3.4: the used column count and width.
        float const gap = style.column_gap_normal ? style.font_size : resolve(style.column_gap, content_width);
        float const room = content_width;
        int count = 1;
        float column_width = room;
        if (style.column_width) {
            float const wanted = std::max(*style.column_width, 0.0f);
            int fit = 1;
            if (wanted + gap > 0)
                fit = std::max(1, static_cast<int>(std::floor((room + gap) / (wanted + gap))));
            else
                fit = style.column_count > 0 ? style.column_count : 1;
            count = style.column_count > 0 ? std::min(style.column_count, fit) : fit;
            column_width = std::max(0.0f, (room + gap) / static_cast<float>(count) - gap);
        } else {
            count = std::max(1, style.column_count);
            column_width = std::max(0.0f, (room - static_cast<float>(count - 1) * gap) / static_cast<float>(count));
        }
        bool const rtl = style.direction == css::Direction::Rtl;
        // column-fill: auto fills each column to the height before the next
        // one: the box's own height, its max-height, else no end at all.
        bool const fill_auto = style.column_fill == ComputedStyle::ColumnFill::Auto;
        bool const ruled = style.column_rule.width > 0 && style.column_rule.style != css::BorderStyle::None
            && style.column_rule.style != css::BorderStyle::Hidden;

        // The content as one column, the spanners in it across the box.
        Box flow;
        flow.style = &style;
        flow.x = content_x;
        flow.y = content_y;
        flow.width = column_width;
        FloatContext column_floats;
        span_scopes.push_back(SpanScope { content_x, content_width, line_clamps.size(), {} });
        span_scopes.back().column_limit = definite_height.value_or(ceiling);
        float const height = layout_children(element, style, content_x, content_y, column_width, flow, list_depth,
            column_floats, false, false, definite_height, nullptr, false, inside_marker);
        std::vector<SpanScope::Span> spans = std::move(span_scopes.back().spans);
        span_scopes.pop_back();
        float end = content_y + height;
        if (std::optional<float> const bottom = column_floats.lowest_bottom())
            end = std::max(end, *bottom);
        // An absolutely positioned box held inside the columns takes room in
        // them as its containing block does: balancing counts it.
        std::function<void(Box const&)> held = [&](Box const& box) {
            for (Box const& child : box.children) {
                if (child.out_of_flow && !child.fixed)
                    end = std::max(end, child.y + child.height);
                held(child);
            }
        };
        held(flow);
        std::sort(spans.begin(), spans.end(),
            [](SpanScope::Span const& a, SpanScope::Span const& b) { return a.top < b.top; });

        // Cut into columns, stretch by stretch between the spanners.
        columns::Breaks const breaks = columns::break_points(flow);
        std::vector<columns::Placement> placements;
        float cursor = content_y;
        float from = content_y;
        for (std::size_t r = 0; r <= spans.size(); ++r) {
            float const to = r < spans.size() ? std::max(from, spans[r].top) : std::max(from, end);
            if (to > from) {
                columns::Breaks const inside = columns::within(breaks, from, to);
                float const most = std::isfinite(ceiling) ? std::max(0.0f, ceiling - (cursor - content_y))
                                                          : to - from;
                bool const filled = fill_auto && spans.empty();
                float column_height = filled ? (definite_height ? *definite_height : most)
                                             : columns::balanced_height(inside, from, to, count, most);
                std::vector<float> const starts = columns::cut(inside, from, to, column_height);
                if (!filled) {
                    // Balanced: as tall as the tallest column's content, and
                    // no taller than the room there is.
                    float tallest = 0;
                    for (std::size_t k = 0; k < starts.size(); ++k)
                        tallest = std::max(tallest, (k + 1 < starts.size() ? starts[k + 1] : to) - starts[k]);
                    column_height = std::min(tallest, std::max(column_height, std::isfinite(most) ? most : tallest));
                }
                for (std::size_t k = 0; k < starts.size(); ++k) {
                    // Each column's offset worked whole, not summed step by
                    // step, so the hundredth column lands where it should.
                    double const along = static_cast<double>(k) * (static_cast<double>(column_width) + static_cast<double>(gap));
                    double const last = static_cast<double>(count - 1) * (static_cast<double>(column_width) + static_cast<double>(gap));
                    float const dx = static_cast<float>(rtl ? last - along : along);
                    placements.push_back({ starts[k], dx, cursor - starts[k], false, starts[k] + column_height });
                    // The rules, between columns that both hold content.
                    // The last row's run to the end of a box of definite
                    // height, the room its columns have.
                    if (ruled && k + 1 < starts.size()) {
                        float const left_edge = content_x + dx;
                        float const x = rtl ? left_edge - gap / 2 : left_edge + column_width + gap / 2;
                        float bottom = cursor + column_height;
                        if (r == spans.size() && definite_height)
                            bottom = std::max(bottom, content_y + *definite_height);
                        fragment.column_rules.push_back({ x, cursor, bottom });
                    }
                }
                cursor += column_height;
            } else {
                placements.push_back({ from, 0, cursor - from, false, from });
            }
            if (r < spans.size()) {
                // The spanner's stretch, across the box below the columns.
                float const top = std::max(from, spans[r].top);
                float const bottom = std::max(top, spans[r].bottom);
                placements.push_back({ top, 0, cursor - top, true, bottom });
                cursor += bottom - top;
                from = bottom;
            }
        }
        // SASHFOLD_COLUMNS_TRACE=1: each multi-column container's flow end,
        // its spanners' stretches and where each stretch of the flow went.
        static bool const traced = [] {
            char const* const set = std::getenv("SASHFOLD_COLUMNS_TRACE");
            return set != nullptr && set[0] == '1';
        }();
        if (traced) {
            std::cerr << "columns: flow end " << end << " spans";
            for (auto const& sp : spans) std::cerr << " [" << sp.top << "," << sp.bottom << "]";
            std::cerr << " placements";
            for (auto const& pl : placements) std::cerr << " (" << pl.start << " dx " << pl.dx << " dy " << pl.dy << (pl.spanner ? " S" : "") << ")";
            std::cerr << " kids";
            for (auto const& kid : flow.children) std::cerr << " " << kid.y << "+" << kid.height;
            std::cerr << "\n";
        }
        columns::distribute(flow, placements);
        for (BoxLink& child : flow.children.links())
            fragment.children.push_back(std::move(child));
        for (TextRun& run : flow.runs)
            fragment.runs.push_back(std::move(run));
        for (Fragment::LineBox const& line : flow.lines)
            fragment.lines.push_back(line);
        // Its baselines (css-align-3 §9.1, as the suite holds them): the
        // highest line of any of its columns, and the lowest — wherever the
        // column slices moved them.
        if (!fragment.first_baseline || !fragment.last_baseline) {
            std::optional<float> highest;
            std::optional<float> lowest;
            auto const walk = [&](auto const& self, Box const& at) -> void {
                for (Fragment::LineBox const& line : at.lines) {
                    highest = highest ? std::min(*highest, line.baseline) : line.baseline;
                    lowest = lowest ? std::max(*lowest, line.baseline) : line.baseline;
                }
                for (Box const& child : at.children) {
                    if (!child.floating && !child.out_of_flow)
                        self(self, child);
                }
            };
            walk(walk, fragment);
            if (highest && !fragment.first_baseline)
                fragment.first_baseline = highest;
            if (lowest && !fragment.last_baseline)
                fragment.last_baseline = lowest;
        }
        return cursor - content_y;
    }

    // Lays out the children of a block container; returns the content height.
    // With `collapse_top` the first child's top margin was applied by the
    // caller, outside this box; with `collapse_bottom` the last child's
    // bottom margin is left out of the height and reported through
    // fragment.collapsed_bottom for the caller to apply.
    // `nodes`, when given, are the children laid out in place of the
    // element's own — an anonymous box's run — and `anonymous` leaves the
    // element's generated boxes out.
    // Whether a node puts anything into the flow of a block container that
    // holds block-level boxes: text that makes a line, or a box of its own.
    // What the walk below would find, asked ahead of it.
    bool in_flow_content(dom::Node const& node, ComputedStyle const& parent_style) const
    {
        if (hidden_by_details(node))
            return false;
        if (node.is_text()) {
            std::u32string const text = decode_utf8(static_cast<dom::Text const&>(node).data);
            if (text.empty())
                return false;
            std::vector<InlineItem> items;
            append_text(text, text_style(node, &parent_style), items, nullptr, &node);
            return std::ranges::any_of(items, makes_line);
        }
        if (!node.is_element())
            return false;
        auto const& element = static_cast<dom::Element const&>(node);
        ComputedStyle const* const style = style_of(element);
        if (!style || style->display == Display::None)
            return false;
        // An element's box in the flow counts whatever it holds: an empty
        // block is a block, and an inline box between blocks is wrapped in
        // an anonymous one that is there though it makes no line.
        if (!is_contents(*style) || holds_only_table_parts(element))
            return !style->out_of_flow() && !is_floating(*style);
        if (before_of(style) || after_of(style))
            return true;
        for (dom::Node const* child : dom::flat_children(element)) {
            if (in_flow_content(*child, *style))
                return true;
        }
        return false;
    }

    // `trim` is text-box-trim as it stands for this box (css-inline-3
    // §6.2): 1 trims the start of its first formatted line, 2 the end of
    // its last, its own asking and what reaches it from around it together.
    float layout_children(dom::Element const& element, ComputedStyle const& style,
        float content_x, float content_y, float content_width, Box& fragment,
        int list_depth, FloatContext& floats, bool collapse_top = false,
        bool collapse_bottom = false, std::optional<float> containing_height = std::nullopt,
        std::vector<dom::Node const*> const* nodes = nullptr, bool no_generated = false,
        std::u32string_view inside_marker = {}, std::uint8_t trim = 0) const
    {
        std::vector<dom::Node const*> const own_children(dom::flat_children(element).begin(), dom::flat_children(element).end());
        std::vector<dom::Node const*> const& children = nodes ? *nodes : own_children;
        // Does this element establish a block or an inline formatting context?
        css::GeneratedBox const* const before = no_generated ? nullptr : before_of(&style);
        css::GeneratedBox const* const after = no_generated ? nullptr : after_of(&style);
        bool const has_block_child = (before && is_block_level(before->style))
            || (after && is_block_level(after->style)) || contains_block_in(children);

        if (!has_block_child) {
            std::vector<InlineItem> items;
            // An inside marker leads the item's own content: it is put on the
            // line before anything else, so the first line begins with it and
            // an empty item still makes a line to hold it.
            if (!inside_marker.empty()) {
                // The marker's text is the counter style's, its suffix
                // with it: the space that ends ". " is the space between
                // marker and content, and a suffix without one puts none.
                std::size_t const last = inside_marker.find_last_not_of(U' ');
                std::u32string const written(inside_marker.substr(0, last == std::u32string_view::npos ? 0 : last + 1));
                bool const spaced = written.size() < inside_marker.size();
                bool const styled = style.generated && style.generated->marker;
                if (style.list_style_type.is_sign() && !styled) {
                    items.push_back(InlineItem { InlineItem::Kind::Word, written, &style, &element });
                    items.push_back(InlineItem { InlineItem::Kind::Space, U" ", &style, &element });
                } else {
                    ComputedStyle const& box = marker_style(style);
                    items.push_back(InlineItem { InlineItem::Kind::BoxStart, {}, &box, &element });
                    if (!written.empty())
                        items.push_back(InlineItem { InlineItem::Kind::Word, written, &box, &element });
                    if (spaced)
                        items.push_back(InlineItem { InlineItem::Kind::Space, U" ", &box, &element });
                    items.push_back(InlineItem { InlineItem::Kind::BoxEnd, {}, &box, &element });
                }
            }
            collect_inline_nodes(children, &element, &style, items, no_generated); // the generated boxes ride along
            if (items.empty())
                return 0;
            apply_first_letter(items, style);
            return layout_lines(items, style, content_x, content_y, content_width, fragment,
                floats, list_depth, containing_height, true, std::numeric_limits<float>::infinity(), trim);
        }

        // Block context: inline runs between blocks wrap in anonymous boxes.
        float cursor = content_y;
        float previous_bottom_margin = 0;
        bool first_in_flow = true;
        // text-box-trim: nothing in the flow has come yet, so what comes
        // next holds this box's first formatted line if anything does. An
        // empty block, or a run of inline boxes that makes no line, ends
        // that as a line does: the first in-flow child then has no line.
        bool trim_start_open = true;
        std::vector<InlineItem> pending_inline;
        int list_index = 0;
        // Only the first line of the block wears ::first-letter, so only the
        // first anonymous run that puts anything on a line is offered it.
        bool first_letter_owed = style.first_letter != nullptr;

        // The inline boxes standing open around whatever the walk is
        // reading, outermost first. §9.2.1.1 splits them around a block
        // child, but a box is still one box to paint: a transparency on it
        // covers what came out of it as much as what stayed on its lines.
        struct OpenInline {
            ComputedStyle const* style;
            dom::Element const* element;
        };
        std::vector<OpenInline> open_inline_boxes;

        // `last` is the flush after everything: its lines end the box.
        auto const flush_inline = [&](bool last = false) {
            // Whitespace-only runs between blocks vanish.
            bool significant = false;
            for (InlineItem const& item : pending_inline) {
                if (makes_line(item))
                    significant = true;
            }
            if (!significant) {
                // No line comes of this content, so an inline-level box
                // out of the flow among it is placed against the line that
                // would have started here.
                // (An inline box that opens and closes here is wrapped in
                // an anonymous block with no line in it; one that a block
                // breaks in two carries on into that block.)
                bool opened = false;
                for (InlineItem const& item : pending_inline) {
                    if (item.kind == InlineItem::Kind::Absolute && item.element && item.style)
                        record_line_start(*item.element, *item.style, style,
                            cursor + previous_bottom_margin, content_x, content_width, floats,
                            first_in_flow);
                    opened = opened || item.kind == InlineItem::Kind::BoxStart;
                    if (opened && item.kind == InlineItem::Kind::BoxEnd)
                        trim_start_open = false;
                }
                pending_inline.clear();
                return;
            }
            if (first_letter_owed && apply_first_letter(pending_inline, style))
                first_letter_owed = false;
            // The inline boxes a block broke before this content carry on
            // through it: each is opened again in front, without an edge,
            // so that its lines here wear its top and bottom borders and
            // its background like the lines before the block did. Those
            // are the boxes that close here without having opened here
            // and, around them, the ones still standing open that did not
            // open here either.
            {
                std::vector<OpenInline> closing; // innermost first
                std::size_t depth = 0;
                for (InlineItem const& item : pending_inline) {
                    if (item.kind == InlineItem::Kind::BoxStart)
                        ++depth;
                    else if (item.kind == InlineItem::Kind::BoxEnd) {
                        if (depth > 0)
                            --depth;
                        else
                            closing.push_back(OpenInline { item.style, item.element });
                    }
                }
                std::size_t const carried = open_inline_boxes.size() > depth ? open_inline_boxes.size() - depth : 0;
                if (carried > 0 || !closing.empty()) {
                    std::vector<InlineItem> resumed;
                    resumed.reserve(carried + closing.size() + pending_inline.size());
                    auto const resume = [&](OpenInline const& box) {
                        resumed.push_back(InlineItem { InlineItem::Kind::BoxStart, {}, box.style, box.element });
                        resumed.back().resumed = true;
                    };
                    for (std::size_t i = 0; i < carried; ++i)
                        resume(open_inline_boxes[i]);
                    for (auto box = closing.rbegin(); box != closing.rend(); ++box)
                        resume(*box);
                    for (InlineItem& item : pending_inline)
                        resumed.push_back(std::move(item));
                    pending_inline = std::move(resumed);
                }
            }
            Box anonymous;
            anonymous.x = content_x;
            anonymous.y = cursor + previous_bottom_margin;
            anonymous.width = content_width;
            float const height = layout_lines(pending_inline, style, content_x,
                cursor + previous_bottom_margin, content_width, anonymous, floats, list_depth,
                containing_height, first_in_flow, std::numeric_limits<float>::infinity(),
                static_cast<std::uint8_t>((trim_start_open ? trim & 1 : 0) | (last ? trim & 2 : 0)));
            trim_start_open = false;
            anonymous.height = height;
            cursor += previous_bottom_margin + height;
            previous_bottom_margin = 0;
            first_in_flow = false;
            fragment.children.push_back(std::move(anonymous));
            pending_inline.clear();
        };

        // A block-level generated box is a block child like any other: its
        // margins join the running one, its clearance puts it below the
        // floats it names (the clearfix idiom), its lines are its text.
        auto const place_generated = [&](css::GeneratedBox const& box, dom::Element const& owner) {
            flush_inline();
            float const margin_top = resolve(box.style.margin_top, content_width);
            float const margin_bottom = resolve(box.style.margin_bottom, content_width);
            bool const held_by_caller = first_in_flow && collapse_top
                && box.style.clear == css::Clear::None;
            float y = cursor + (held_by_caller ? 0.0f : collapse_margins(previous_bottom_margin, margin_top));
            if (box.style.clear != css::Clear::None)
                y = floats.cleared_y(box.style.clear, y);
            Box child = layout_generated_block(box, owner, content_x, y, content_width, floats, std::nullopt,
                std::nullopt, containing_height);
            cursor = child.y + child.height;
            previous_bottom_margin = margin_bottom;
            first_in_flow = false;
            trim_start_open = false;
            fragment.children.push_back(std::move(child));
        };
        // `owner` is the element the box is generated for: this one, or a
        // display: contents one whose boxes stand among this one's.
        auto const place_or_append = [&](css::GeneratedBox const& box, dom::Element const& owner) {
            if (!is_contents(box.style) && box.style.out_of_flow()) {
                // An absolutely positioned generated box takes nothing from
                // the flow: it goes with the inline content as an element
                // child would, placed from where it would have been.
                pending_inline.push_back(InlineItem { InlineItem::Kind::Absolute, {}, &box.style, &owner });
                return;
            }
            if (!is_contents(box.style) && is_floating(box.style)) {
                // As a float child: with the inline content when there is
                // some, else placed here between the blocks.
                bool content = false;
                for (InlineItem const& item : pending_inline) {
                    if (makes_line(item))
                        content = true;
                }
                if (content)
                    pending_inline.push_back(InlineItem { InlineItem::Kind::Float, {}, &box.style, &owner });
                else
                    place_float(owner, box.style, content_x, content_x + content_width,
                        cursor + previous_bottom_margin, list_depth, floats, fragment,
                        style.direction == css::Direction::Rtl, containing_height);
            } else if (is_block_level(box.style)) {
                place_generated(box, owner);
            } else {
                append_generated(box, owner, pending_inline);
            }
        };
        if (before)
            place_or_append(*before, element);

        // The children in a block context: text and inline-level boxes
        // gather into the pending inline content; a block-level box is a
        // block child — at any depth through inline boxes, which CSS 2.1
        // §9.2.1.1 breaks around it, their content before and after it
        // staying inline (their generated boxes at either end).
        // Where the walk stands at each depth, so that a block child can be
        // told whether anything in the flow comes after it: the last one
        // takes the trim of this box's last line into itself.
        struct WalkFrame {
            std::vector<dom::Node const*> const* siblings;
            std::size_t const* at;
            ComputedStyle const* holder;
        };
        std::vector<WalkFrame> walk_frames;
        auto const in_flow_follows = [&] {
            if (after)
                return true;
            for (std::size_t depth = walk_frames.size(); depth-- > 0;) {
                WalkFrame const& frame = walk_frames[depth];
                if (depth > 0 && after_of(frame.holder))
                    return true;
                for (std::size_t later = *frame.at + 1; later < frame.siblings->size(); ++later) {
                    if (in_flow_content(*(*frame.siblings)[later], *frame.holder))
                        return true;
                }
            }
            return false;
        };
        std::function<void(std::vector<dom::Node const*> const&, dom::Element const*, ComputedStyle const&)> walk;
        walk = [&](std::vector<dom::Node const*> const& siblings, dom::Element const* parent_element,
                   ComputedStyle const& parent_style) {
        std::size_t i = 0;
        walk_frames.push_back(WalkFrame { &siblings, &i, &parent_style });
        struct Leaves {
            std::vector<WalkFrame>& frames;
            ~Leaves() { frames.pop_back(); }
        } const leaves { walk_frames };
        for (; i < siblings.size(); ++i) {
            dom::Node const* child = siblings[i];
            if (hidden_by_details(*child))
                continue;
            if (child->is_text()) {
                std::u32string const text = decode_utf8(static_cast<dom::Text const*>(child)->data);
                if (!text.empty())
                    append_text(text, text_style(*child, &parent_style), pending_inline, parent_element, child);
                continue;
            }
            if (!child->is_element())
                continue;
            auto const& child_element = static_cast<dom::Element const&>(*child);
            ComputedStyle const* child_style = style_of(child_element);
            if (!child_style || child_style->display == Display::None)
                continue;
            if (is_contents(*child_style) && !holds_only_table_parts(child_element)) {
                // Its boxes are this box's children, where it stands.
                if (css::GeneratedBox const* const own_before = before_of(child_style))
                    place_or_append(*own_before, child_element);
                std::vector<dom::Node const*> const grandchildren(dom::flat_children(child_element).begin(),
                    dom::flat_children(child_element).end());
                walk(grandchildren, &child_element, *child_style);
                if (css::GeneratedBox const* const own_after = after_of(child_style))
                    place_or_append(*own_after, child_element);
                continue;
            }
            if (starts_table_run(child_element, *child_style)) {
                // A run of table parts outside a table: an anonymous table
                // around them (CSS 2.1 §17.2.1), a block child of this box
                // with no margins, beside the floats like any formatting
                // context root.
                std::vector<dom::Node const*> const run = table_run(siblings, i);
                flush_inline();
                float const table_y = cursor + previous_bottom_margin;
                FloatContext::Band const band = floats.band_at(table_y, content_x, content_x + content_width);
                ComputedStyle const& anonymous_table = anonymous_style(parent_style, Display::Table);
                Box box = layout_table(nullptr, parent_element, run, anonymous_table, band.left, table_y,
                    std::max(0.0f, band.right - band.left), list_depth, floats, BlockOptions {});
                cursor = box.y + box.height;
                previous_bottom_margin = 0;
                first_in_flow = false;
                trim_start_open = false;
                fragment.children.push_back(std::move(box));
                continue;
            }
            if (child_style->out_of_flow()) {
                if (child_style->blockified) {
                    // It was inline-level before the flow let it go (CSS 2.1
                    // §9.7), so it stands where the inline box would have
                    // begun — on the line, not below it. The line layout
                    // knows where that is, so it goes into the line's own
                    // content; a run that never makes a line is caught
                    // where the content is given up.
                    pending_inline.push_back(
                        InlineItem { InlineItem::Kind::Absolute, {}, child_style, &child_element });
                    continue;
                }
                // Out of the flow; it remembers where it would have been:
                // below the inline content gathered so far, taken as one
                // line (the common menu-under-a-link case; a longer run
                // before it lands short).
                bool pending_content = false;
                for (InlineItem const& item : pending_inline) {
                    if (makes_line(item))
                        pending_content = true;
                }
                bool const static_rtl = style.direction == css::Direction::Rtl;
                float const static_y = cursor + previous_bottom_margin + (pending_content ? line_height_of(style) : 0.0f);
                unsigned const recorded = record_out_of_flow(child_element, *child_style,
                    std::make_pair(static_rtl ? content_x + content_width : content_x, static_y), static_rtl);
                give_block_static_area(recorded, content_x, content_x + content_width, static_y, static_rtl);
                continue;
            }
            if (is_floating(*child_style)) {
                // A float among inline content rides with that content; one
                // between blocks is placed here, outside the flow (its
                // siblings' margins still collapse across it).
                bool content = false;
                for (InlineItem const& item : pending_inline) {
                    if (makes_line(item))
                        content = true;
                }
                if (content)
                    pending_inline.push_back(
                        InlineItem { InlineItem::Kind::Float, {}, child_style, &child_element });
                else
                    place_float(child_element, *child_style, content_x, content_x + content_width,
                        cursor + previous_bottom_margin, list_depth, floats, fragment,
                        style.direction == css::Direction::Rtl, containing_height);
                continue;
            }
            if (!is_block_level(*child_style)) {
                if (splits_around_blocks(child_element, *child_style)) {
                    // The box opens before the block breaks it and closes
                    // after: the run before the block draws no right edge,
                    // the run after it no left one (CSS 2.1 §9.2.1.1).
                    std::size_t const first = pending_inline.size();
                    pending_inline.push_back(
                        InlineItem { InlineItem::Kind::BoxStart, {}, child_style, &child_element });
                    // (A block-level generated box of its own breaks it as
                    // a block child does.)
                    open_inline_boxes.push_back(OpenInline { child_style, &child_element });
                    if (css::GeneratedBox const* const own_before = before_of(child_style))
                        place_or_append(*own_before, child_element);
                    std::vector<dom::Node const*> const grandchildren(dom::flat_children(child_element).begin(),
                        dom::flat_children(child_element).end());
                    walk(grandchildren, &child_element, *child_style);
                    if (css::GeneratedBox const* const own_after = after_of(child_style))
                        place_or_append(*own_after, child_element);
                    open_inline_boxes.pop_back();
                    pending_inline.push_back(
                        InlineItem { InlineItem::Kind::BoxEnd, {}, child_style, &child_element });
                    mark_aligned(pending_inline, first, *child_style, moves_content(*child_style));
                    continue;
                }
                collect_inline_element(child_element, *child_style, pending_inline);
                continue;
            }

            flush_inline();

            float const margin_top = resolve(child_style->margin_top, content_width);
            float const margin_bottom = resolve(child_style->margin_bottom, content_width);
            // Adjoining margins collapse: the previous sibling's bottom, this
            // child's top, and whatever reaches through the child's own top
            // edge from inside it. A first child whose margin the caller
            // already applied through this box's top edge starts flush.
            bool const empty = is_empty_block(child_element, *child_style, content_width);
            float const effective_top = collapse_margins(margin_top,
                collapsed_through_top(child_element, *child_style, content_width));
            // A cleared child's margin never went through this box's top edge.
            bool const held_by_caller = first_in_flow && collapse_top
                && child_style->clear == css::Clear::None;
            float const gap = held_by_caller ? 0.0f : collapse_margins(previous_bottom_margin, effective_top);
            int const child_list_depth = child_element.is_html("ul") || child_element.is_html("ol")
                ? list_depth + 1
                : list_depth;
            float child_y = cursor + gap;
            float child_x = content_x;
            float child_width = content_width;
            // Clearance: the box starts below the floats its clear names.
            if (child_style->clear != css::Clear::None)
                child_y = floats.cleared_y(child_style->clear, child_y);
            // A box with its own formatting context keeps clear of the floats
            // beside it: narrower next to them, or below them when it cannot fit.
            if (establishes_bfc(*child_style)) {
                FloatContext::Band band = floats.band_at(child_y, content_x, content_x + content_width);
                if (!child_style->width.is_auto()) {
                    float const needed = resolve(child_style->width, content_width)
                        + resolve(child_style->padding_left, content_width)
                        + resolve(child_style->padding_right, content_width)
                        + child_style->border_left.width + child_style->border_right.width
                        + resolve(child_style->margin_left, content_width)
                        + resolve(child_style->margin_right, content_width);
                    while (needed > band.right - band.left) {
                        std::optional<float> const next = floats.next_bottom(child_y);
                        if (!next)
                            break;
                        child_y = *next;
                        band = floats.band_at(child_y, content_x, content_x + content_width);
                    }
                }
                child_x = band.left;
                child_width = std::max(0.0f, band.right - band.left);
            }
            // A spanner stands across its multi-column container, all of
            // its width, clear of the columns' floats.
            // So does a multi-column fieldset's rendered legend: it belongs
            // to the fieldset, not to the columns its content fills (HTML
            // §15.3.13).
            auto const rendered_legend = [&] {
                if (!style.multicol() || !element.is_html("fieldset") || !child_element.is_html("legend")
                    || is_floating(*child_style) || child_style->out_of_flow())
                    return false;
                for (dom::Node const* sibling : dom::flat_children(element)) {
                    if (sibling->is_element() && static_cast<dom::Element const*>(sibling)->is_html("legend"))
                        return sibling == &child_element;
                }
                return false;
            };
            bool const spanner = !span_scopes.empty() && span_scopes.back().depth == line_clamps.size()
                && span_scopes.back().blocked == 0
                && ((child_style->column_span_all
                        && (style.multicol() || style.display == Display::Block || style.display == Display::ListItem))
                    || rendered_legend());
            if (spanner) {
                child_x = span_scopes.back().x;
                child_width = span_scopes.back().width;
            }
            BlockOptions child_options;
            child_options.containing_height = containing_height;
            child_options.containing_rtl = style.direction == css::Direction::Rtl;
            // justify-items is a block container's for its own children:
            // a block inside an inline box has no such parent (css-align-3 §6.3).
            if (open_inline_boxes.empty())
                child_options.containing_justify_items = style.justify_items_word;
            if (style.text_align_blocks)
                child_options.containing_block_align = style.text_align == css::TextAlign::Left ? 1
                    : style.text_align == css::TextAlign::Right                               ? 3
                                                                                              : 2;
            // A list item counts here, before it is laid out, because an
            // inside marker is content the item lays out around (§12.5.1);
            // an outside one is hung on the box afterwards.
            bool const list_item = child_style->display == Display::ListItem;
            bool const marker_inside
                = list_item && child_style->list_style_position == css::ListStylePosition::Inside;
            if (list_item) {
                // The number is the `list-item` counter's, settled in the
                // cascade, so `start`, `value` and an author's own reset all
                // reach the marker; layout only reads it.
                ++list_index;
                if (marker_inside)
                    child_options.inside_marker
                        = marker_text(*child_style, child_style->list_item_value);
            }
            if (trim && !spanner)
                child_options.trim = static_cast<std::uint8_t>(
                    (trim_start_open ? trim & 1 : 0) | ((trim & 2) && !in_flow_follows() ? 2 : 0));
            trim_start_open = false;
            Box child_fragment = layout_block(child_element, *child_style, child_x, child_y,
                child_width, child_list_depth, floats, child_options);
            if (establishes_bfc(*child_style) && !floats.floats.empty() && !spanner) {
                // Its border box must not overlap a float anywhere along its
                // height (§9.5): a float starting lower narrows it (an auto
                // width is laid out again in the narrower room) or, when a
                // written width no longer fits, sends it below the next float.
                for (int round = 0; round < 6; ++round) {
                    FloatContext::Band const over = floats.band_over(child_y,
                        child_y + child_fragment.height, content_x, content_x + content_width);
                    float const room = std::max(0.0f, over.right - over.left);
                    float const needed = child_style->width.is_auto()
                        ? 0.0f
                        : child_fragment.width + resolve(child_style->margin_left, content_width)
                            + resolve(child_style->margin_right, content_width);
                    if (needed > room + 0.01f) {
                        std::optional<float> const next = floats.next_bottom(child_y);
                        if (!next || *next <= child_y)
                            break;
                        child_y = *next;
                        FloatContext::Band const band = floats.band_at(child_y, content_x, content_x + content_width);
                        child_x = band.left;
                        child_width = std::max(0.0f, band.right - band.left);
                    } else if (room >= child_width - 0.01f && over.left <= child_x + 0.01f) {
                        break; // laid out in a room no wider than what its whole height allows
                    } else {
                        child_x = over.left;
                        child_width = room;
                    }
                    child_fragment = layout_block(child_element, *child_style, child_x, child_y,
                        child_width, child_list_depth, floats, child_options);
                }
            }
            // An inline box the flow broke around this block still paints as
            // one box, so a transparency on it fades the block too. The
            // painter reads a box's alpha off its style, so the block is
            // given a style of its own with the open boxes' alphas joined
            // into its own. ⚠ Each block that came out of the same inline
            // box is then its own group rather than all of them and the
            // lines being one, which shows only where two of them overlap.
            // A filter on such a box passes over the block the same way: the
            // block's own list first, then each open box's, innermost first.
            {
                float fade = 1;
                bool filtered = false;
                for (OpenInline const& open : open_inline_boxes) {
                    fade *= open.style->opacity;
                    filtered = filtered || open.style->filter != nullptr;
                }
                if (fade < 1 || filtered) {
                    std::shared_ptr<ComputedStyle> const joined = owned_copy(*child_style);
                    joined->opacity *= fade;
                    if (filtered) {
                        css::FilterList list = child_style->filter ? *child_style->filter : css::FilterList {};
                        for (auto open = open_inline_boxes.rbegin(); open != open_inline_boxes.rend(); ++open) {
                            if (open->style->filter)
                                list.insert(list.end(), open->style->filter->begin(), open->style->filter->end());
                        }
                        joined->filter = std::make_shared<css::FilterList const>(std::move(list));
                    }
                    child_fragment.style = joined.get();
                    child_fragment.stacking_context = true;
                }
            }
            // Relative: laid out in flow, then shifted once the flow has read
            // its bottom; sticky stays put until scroll containers land.
            // Either paints in the positioned layer.
            auto const hand_over = [&](Box& box) {
                mark_positioned(box, *child_style, content_width, style.direction == css::Direction::Rtl, containing_height);
                fragment.children.push_back(std::move(box));
            };

            if (list_item && !marker_inside)
                add_list_marker(child_fragment, *child_style, element, child_style->list_item_value);

            float const effective_bottom = collapse_margins(margin_bottom, child_fragment.collapsed_bottom);
            if (spanner) {
                // The stretch of the flow it takes: from the end of what
                // came before it to its bottom margin edge. Laid out again
                // (a measuring pass, a float beside it), it is the same one.
                SpanScope& scope = span_scopes.back();
                SpanScope::Span const span { &child_element, cursor,
                    child_fragment.y + child_fragment.height + std::max(0.0f, margin_bottom) };
                auto const it = std::find_if(scope.spans.begin(), scope.spans.end(),
                    [&](SpanScope::Span const& known) { return known.element == &child_element; });
                if (it != scope.spans.end())
                    *it = span;
                else
                    scope.spans.push_back(span);
            }
            if (empty) {
                // The box takes no room and its margins meet: they join the
                // running margin — unless the caller holds them already,
                // having applied them through this box's top edge. A box
                // holding a float ended the caller's walk after its top
                // margin: its bottom margin starts the running margin here.
                bool const holds_float = contains_float(child_element);
                if (!held_by_caller)
                    previous_bottom_margin = collapse_margins(
                        collapse_margins(previous_bottom_margin, effective_top), effective_bottom);
                else if (holds_float)
                    previous_bottom_margin = effective_bottom;
                if (holds_float)
                    first_in_flow = false;
                hand_over(child_fragment);
                continue;
            }
            cursor = child_fragment.y + child_fragment.height;
            previous_bottom_margin = effective_bottom;
            first_in_flow = false;
            hand_over(child_fragment);
        }
        };
        walk(children, &element, style);
        if (after)
            place_or_append(*after, element);
        flush_inline(true);
        if (collapse_bottom) {
            fragment.collapsed_bottom = previous_bottom_margin;
            return cursor - content_y;
        }
        return cursor - content_y + previous_bottom_margin;
    }

    // A block-level ::before or ::after box: its own edges and width from
    // its style, its text laid out in lines inside, no children of its own.
    // A flex line hands it settled content sizes. `containing_height` is
    // the height its percentages are of, when the box it is in has one.
    Box layout_generated_block(css::GeneratedBox const& box, dom::Element const& element,
        float x, float y, float containing_width, FloatContext& floats,
        std::optional<float> settled_width = std::nullopt,
        std::optional<float> settled_height = std::nullopt,
        std::optional<float> containing_height = std::nullopt) const
    {
        ComputedStyle const& style = box.style;
        Box fragment;
        fragment.element = &element;
        fragment.style = &style;
        float const margin_left = resolve(style.margin_left, containing_width);
        float const margin_right = resolve(style.margin_right, containing_width);
        float const padding_left = resolve(style.padding_left, containing_width);
        float const padding_right = resolve(style.padding_right, containing_width);
        float const padding_top = resolve(style.padding_top, containing_width);
        float const padding_bottom = resolve(style.padding_bottom, containing_width);
        float const horizontal_edges = padding_left + padding_right + style.border_left.width
            + style.border_right.width;
        float border_box_width;
        if (settled_width)
            border_box_width = *settled_width + horizontal_edges;
        else if (style.width.is_auto())
            border_box_width = clamp_width(style,
                                   containing_width - margin_left - margin_right - horizontal_edges,
                                   containing_width, horizontal_edges)
                + horizontal_edges;
        else
            border_box_width = clamp_width(style,
                                   as_content_size(style, resolve(style.width, containing_width), horizontal_edges),
                                   containing_width, horizontal_edges)
                + horizontal_edges;
        if (border_box_width < 0)
            border_box_width = 0;
        fragment.x = x + margin_left;
        fragment.y = y;
        fragment.width = border_box_width;
        float const content_x = fragment.x + style.border_left.width + padding_left;
        float const content_width = std::max(0.0f, border_box_width - horizontal_edges);
        float const content_y = fragment.y + style.border_top.width + padding_top;
        std::vector<InlineItem> items;
        std::u32string const text = decode_utf8(box.text);
        if (!text.empty())
            append_text(text, &style, items, &element);
        float content_height = items.empty()
            ? 0.0f
            : layout_lines(items, style, content_x, content_y, content_width, fragment, floats, 0);
        float const vertical_edges
            = padding_top + padding_bottom + style.border_top.width + style.border_bottom.width;
        if (settled_height)
            content_height = *settled_height;
        else if (std::optional<float> const written = definite_height_of(style, containing_height, vertical_edges))
            content_height = clamp_height(style, *written, containing_height, vertical_edges);
        else if (style.aspect_ratio.ratio > 0)
            // The height its ratio makes of its width, and no less than
            // its content (css-sizing-4 §5.1).
            content_height = clamp_height(style,
                std::max(content_height,
                    sizes_border_box(style) ? border_box_width / style.aspect_ratio.ratio - vertical_edges
                                            : content_width / style.aspect_ratio.ratio),
                containing_height, vertical_edges);
        else
            content_height = clamp_height(style, content_height, containing_height, vertical_edges);
        fragment.height = content_height + style.border_top.width + style.border_bottom.width
            + padding_top + padding_bottom;
        // An effect that composites the box as one unit (opacity, a filter,
        // a clip path, a mask) makes a generated box a stacking context, as
        // it does an element's.
        fragment.stacking_context = fragment.stacking_context || style.effects_stack();
        return fragment;
    }

    // A single inline ELEMENT child of a block container (helper so its own
    // style applies, unlike collect_inline which starts at the children).
    void collect_inline_element(dom::Element const& element, ComputedStyle const& style,
        std::vector<InlineItem>& items) const
    {
        if (is_floating(style)) {
            items.push_back(InlineItem { InlineItem::Kind::Float, {}, &style, &element });
            return;
        }
        std::size_t const first = items.size();
        if (drawn_whole(element)) {
            items.push_back(InlineItem { InlineItem::Kind::Control, {}, &style, &element });
        } else if (element.is_html("br")) {
            InlineItem item(InlineItem::Kind::HardBreak, {}, &style, &element);
            item.clear = break_clear(element, style);
            items.push_back(std::move(item));
        } else if (shows_replaced(element)) {
            append_image(element, &style, items);
        } else if (atomic_inline_box(element, style)) {
            items.push_back(InlineItem { InlineItem::Kind::Block, {}, &style, &element });
        } else {
            items.push_back(InlineItem { InlineItem::Kind::BoxStart, {}, &style, &element });
            collect_inline(element, &style, items);
            items.push_back(InlineItem { InlineItem::Kind::BoxEnd, {}, &style, &element });
        }
        mark_aligned(items, first, style, moves_content(style));
    }

    // The text of a list item's marker (css-lists-3 §3.2): the item's
    // number as its counter style writes it, between the style's prefix
    // and suffix — ". " after a number, a space after a sign — or the
    // string the property gave. Empty for `list-style-type: none`.
    // Whether ::marker's content writes the marker (or says there is none),
    // rather than the list style.
    static bool marker_has_content(ComputedStyle const& style)
    {
        return style.generated && style.generated->marker && style.generated->marker->style.content.kind != css::Content::Kind::Normal;
    }

    static std::u32string marker_text(ComputedStyle const& style, css::CounterValue index)
    {
        if (marker_has_content(style)) {
            css::GeneratedBox const& box = *style.generated->marker;
            return box.style.content.kind == css::Content::Kind::Items ? decode_utf8(box.text) : std::u32string();
        }
        css::CounterFlow flow;
        flow.rtl = style.direction == css::Direction::Rtl;
        if (style.writing_mode == css::WritingMode::VerticalRl || style.writing_mode == css::WritingMode::SidewaysRl)
            flow.lines = css::CounterFlow::Lines::VerticalRl;
        else if (style.writing_mode == css::WritingMode::VerticalLr || style.writing_mode == css::WritingMode::SidewaysLr)
            flow.lines = css::CounterFlow::Lines::VerticalLr;
        return decode_utf8(css::marker_string(index, style.list_style_type, flow));
    }

    // A flex or grid item keeps display: list-item (css-display-3 §2.7
    // blockifies it to itself) and with it its marker: written inside its
    // box before it is laid out, or hung beside it after.
    static void inside_item_marker(ComputedStyle const& style, BlockOptions& options)
    {
        if (style.display == Display::ListItem && style.list_style_position == css::ListStylePosition::Inside)
            options.inside_marker = marker_text(style, style.list_item_value);
    }

    void hang_item_marker(Box& box, ComputedStyle const& style, dom::Element const& element) const
    {
        if (style.display == Display::ListItem && style.list_style_position != css::ListStylePosition::Inside)
            add_list_marker(box, style, element, style.list_item_value);
    }

    void add_list_marker(Box& item_fragment, ComputedStyle const& style,
        dom::Element const& list_parent, css::CounterValue index) const
    {
        (void)list_parent;
        float const gap = style.font_size * 0.4f;
        float const baseline = item_fragment.y + style.border_top.width
            + resolve(style.padding_top, 0) + ascent_in_line(style);
        // A picture for a marker (css-lists-3 §3.1), when it could be
        // fetched: at its natural size, standing on the first line's
        // baseline as a picture in a line does; while it cannot be shown
        // the list-style-type's marker stands in for it.
        if (style.list_style_image && !style.list_style_image->url.empty() && css_images) {
            auto const found = css_images->find(style.list_style_image->url);
            if (found != css_images->end() && found->second && found->second->width() > 0 && found->second->height() > 0) {
                // (image-orientation: none shows it as it was stored.)
                std::shared_ptr<Bitmap const> const shown = style.image_orientation_none ? as_stored(found->second) : found->second;
                // Its natural size, a side it lacks taken from the other by
                // its ratio, else from the default object size of 1em square
                // (css-images-3 §5.2): an SVG picture may give no size.
                Bitmap const& bitmap = *shown;
                Bitmap::NaturalSize const& natural = bitmap.natural;
                float const per_pixel = device_scale / (natural.density > 0 ? natural.density : 1.0f);
                float const ratio = static_cast<float>(bitmap.width()) / static_cast<float>(bitmap.height());
                float width = static_cast<float>(bitmap.width()) * per_pixel;
                float height = static_cast<float>(bitmap.height()) * per_pixel;
                if (!natural.width && !natural.height) {
                    width = style.font_size;
                    height = natural.ratio ? width / ratio : style.font_size;
                } else if (!natural.width) {
                    width = natural.ratio ? height * ratio : style.font_size;
                } else if (!natural.height) {
                    height = natural.ratio ? width / ratio : style.font_size;
                }
                float const x = style.direction == css::Direction::Rtl ? item_fragment.x + item_fragment.width + gap
                                                                       : item_fragment.x - width - gap;
                // Its own plain style: the item's would paint the item's
                // background and borders around the picture.
                std::shared_ptr<ComputedStyle> const plain = owned_copy(ComputedStyle {});
                plain->visibility = style.visibility;
                Box picture;
                picture.style = plain.get();
                picture.x = x;
                picture.y = baseline - height;
                picture.width = width;
                picture.height = height;
                picture.image = Fragment::ImageBox { shown, x, baseline - height, width, height, std::nullopt };
                item_fragment.children.insert(item_fragment.children.begin(), std::move(picture));
                return;
            }
        }
        // A gradient has no size of its own: the marker is 1em square
        // (css-lists-3 §3.1, the default object size), drawn as the one
        // background layer of a plain box.
        if (style.list_style_image && style.list_style_image->gradient) {
            float const side = style.font_size;
            float const x = style.direction == css::Direction::Rtl ? item_fragment.x + item_fragment.width + gap
                                                                   : item_fragment.x - side - gap;
            std::shared_ptr<ComputedStyle> const plain = owned_copy(ComputedStyle {});
            plain->visibility = style.visibility;
            plain->background_images = std::make_shared<std::vector<css::BackgroundImage> const>(1, *style.list_style_image);
            Box picture;
            picture.style = plain.get();
            picture.x = x;
            picture.y = baseline - side;
            picture.width = side;
            picture.height = side;
            item_fragment.children.insert(item_fragment.children.begin(), std::move(picture));
            return;
        }
        std::u32string marker = marker_text(style, index);
        // The marker is drawn in ::marker's style where rules gave it one:
        // its font and its color.
        ComputedStyle const& drawn = style.generated && style.generated->marker ? marker_style(style) : style;
        // A sign hangs a fixed way off the item; text ends where its
        // style's suffix ends, so the space that closes ". " is the gap.
        float text_gap = gap;
        if (std::size_t const last = marker.find_last_not_of(U' '); last == std::u32string::npos) {
            return;
        } else if (!style.list_style_type.is_sign() || marker_has_content(style)) {
            text_gap = last + 1 < marker.size() ? measure(drawn, std::u32string(marker.size() - last - 1, U' ')) : 0.0f;
            marker.erase(last + 1);
        } else {
            marker.erase(last + 1);
        }
        // The text reads in the item's direction, apart from the item's
        // own text: a number's full stop stands on its left in a
        // right-to-left item, and a numeral of right-to-left letters reads
        // that way in any.
        bool reorder = style.direction == css::Direction::Rtl;
        for (char32_t const c : marker)
            reorder = reorder || c >= 0x0590;
        if (reorder) {
            BidiParagraph const resolved = bidi_resolve(marker, style.direction == css::Direction::Rtl ? 1 : 0);
            std::u32string visual;
            for (std::size_t const at : bidi_visual_order(resolved))
                visual += marker[at];
            marker = std::move(visual);
        }
        float const width = measure(drawn, marker);
        // The marker hangs off the start edge, which is the right one in a
        // right-to-left item (css-lists-3 §3.2).
        float const x = style.direction == css::Direction::Rtl
            ? item_fragment.x + item_fragment.width + text_gap
            : item_fragment.x - width - text_gap;
        item_fragment.runs.insert(item_fragment.runs.begin(),
            TextRun { x, baseline, std::move(marker), &drawn, item_fragment.element, &fonts_for(drawn),
                width });
    }

    // --- Floats -----------------------------------------------------------------


    // The min-content and max-content widths of a run of inline items. The
    // narrowest line holds the widest piece a line may not end inside, so
    // the words are cut at their break opportunities first, as layout cuts
    // them: a run of ideographs is as narrow as its widest one.
    // `indent` is the block's text-indent when these items open its first
    // line: that line is longer by it, so the widest line is, and so is
    // the narrowest when its first piece is what sets it.
    // With `first_line_of` a block whose ::first-line style dresses this run
    // (its first line), the run is measured as that line would draw it:
    // whole, for the widest line, which puts it all on the first line; and
    // for the narrowest, its first piece dressed and the rest as they are.
    Intrinsic inline_intrinsic(std::vector<InlineItem> const& source_items, float indent,
        ComputedStyle const* first_line_of) const
    {
        if (!first_line_of || !first_line_of->first_line)
            return inline_intrinsic(source_items, indent);
        std::map<ComputedStyle const*, ComputedStyle const*> made;
        std::vector<InlineItem> dressed = source_items;
        for (InlineItem& item : dressed) {
            bool const on_line = item.kind == InlineItem::Kind::Word || item.kind == InlineItem::Kind::Space
                || item.kind == InlineItem::Kind::BoxStart || item.kind == InlineItem::Kind::BoxEnd;
            if (item.style && on_line)
                item.style = first_line_variant(item.style, *first_line_of, made);
        }
        Intrinsic const whole = inline_intrinsic(dressed, indent);
        std::vector<InlineItem> first_piece;
        for (std::size_t i = 0; i < dressed.size(); ++i) {
            if (i > 0 && (dressed[i].kind == InlineItem::Kind::Space || dressed[i].kind == InlineItem::Kind::HardBreak))
                break;
            first_piece.push_back(dressed[i]);
        }
        Intrinsic const own = inline_intrinsic(source_items, indent);
        Intrinsic result;
        result.max = whole.max;
        result.min = std::max(own.min, inline_intrinsic(first_piece, indent).min);
        return result;
    }

    Intrinsic inline_intrinsic(std::vector<InlineItem> const& source_items, float indent = 0) const
    {
        std::vector<std::uint8_t> no_levels;
        std::vector<InlineItem> const items = wrap_opportunities(source_items, no_levels);
        Intrinsic result;
        float line = indent;
        float first = indent; // what the first piece on the first line carries besides itself
        float pending_space = 0;
        auto const add = [&](float width) {
            if (line > 0)
                line += pending_space;
            pending_space = 0;
            line += width;
        };
        // The narrowest line a piece asks for: the piece, and the indent
        // when it is the first of the block.
        auto const narrowest = [&](float width) {
            result.min = std::max(result.min, width + first);
            first = 0;
        };
        for (InlineItem const& item : items) {
            switch (item.kind) {
            case InlineItem::Kind::Word: {
                bool const shapes = !fonts_for(*item.style).builtin_alone();
                std::u32string const word = drawn_text(item.text, shapes);
                float width = 0;
                if (shapes) {
                    // With the letters around it, as a line shapes it.
                    std::u32string before;
                    std::u32string after;
                    word_context_of(items, static_cast<std::size_t>(&item - items.data()), word, before, after);
                    width = fonts_for(*item.style).shape(word, shaping_for(*item.style, false, true), before, after)->width;
                } else {
                    width = measure(*item.style, word);
                }
                // The spaces a word ends with hang past a line's end, so
                // they do not hold the narrowest line open — but under
                // break-spaces, where they take their room.
                WhiteSpace const mode = item.style->white_space;
                std::size_t const head = trailing_spaces_from(word, mode);
                float const hang = head < word.size() && mode != WhiteSpace::BreakSpaces
                    ? measure(*item.style, std::u32string_view(word).substr(head))
                    : 0.0f;
                // overflow-wrap: anywhere (and word-break: break-word) may
                // slice the word anywhere, and its slices count here: the
                // narrowest line is one glyph. break-word slices the same
                // but does not count (css-text-3 §5.5).
                bool const anywhere = item.style->overflow_wrap == css::OverflowWrap::Anywhere
                    || item.style->word_break == css::WordBreak::BreakWord;
                float piece = width - hang;
                // A piece that hyphenates after itself ends its line with the
                // hyphen, which the narrowest line has to hold as well.
                if (hyphenates_after(item))
                    piece += measure(*item.style, hyphen_text(*item.style));
                if (anywhere && fonts_for(*item.style).builtin_alone()) {
                    piece = 0;
                    for (std::size_t i = 0; i < head; ++i)
                        piece = std::max(piece, measure(*item.style, std::u32string_view(word).substr(i, 1)));
                } else if (anywhere) {
                    // The widest cluster: a slice never ends inside one.
                    piece = 0;
                    std::shared_ptr<text::ShapedText const> const shaped
                        = fonts_for(*item.style).shape(word, shaping_for(*item.style, false, true));
                    std::vector<float> lefts;
                    std::vector<float> rights;
                    shaped->character_edges(lefts, rights);
                    for (std::size_t i = 0; i < head && i < lefts.size();) {
                        std::size_t const next = std::min(shaped->cluster_end_of(i), head);
                        float cluster_width = 0;
                        for (std::size_t c = i; c < next; ++c)
                            cluster_width += rights[c] - lefts[c];
                        piece = std::max(piece, cluster_width);
                        i = next;
                    }
                }
                narrowest(piece);
                add(width);
                break;
            }
            case InlineItem::Kind::Space:
                pending_space += measure(*item.style, item.text);
                break;
            case InlineItem::Kind::BoxStart:
            case InlineItem::Kind::BoxEnd: {
                // The edge sticks to what it opens or closes, so it widens
                // the narrowest line as well as the widest. A percentage
                // margin or padding measures nothing here, as everywhere an
                // intrinsic width is asked for.
                float const edge
                    = inline_edge(*item.style, item.kind == InlineItem::Kind::BoxStart, 0);
                if (edge != 0) {
                    result.min = std::max(result.min, edge + first);
                    add(edge);
                }
                break;
            }
            case InlineItem::Kind::Absolute:
                break; // takes no room
            case InlineItem::Kind::HardBreak:
            case InlineItem::Kind::SoftBreak:
                result.max = std::max(result.max, line);
                line = 0;
                pending_space = 0;
                break;
            case InlineItem::Kind::Image: {
                std::optional<ReplacedSize> const size = replaced_size(*item.element, *item.style,
                    item.image.get(), item.image_density, 0, measuring_height, device_scale,
                    represents_nothing(*item.element), css::is_vertical(frame_mode));
                InlineEdges const edges = inline_edges(*item.style, 0);
                float const width = size
                    ? edges.margin_left + edges.left + size->width + edges.right + edges.margin_right
                    : 0;
                narrowest(width);
                add(width);
                break;
            }
            case InlineItem::Kind::Float:
            case InlineItem::Kind::Block: {
                Intrinsic const box = block_intrinsic(*item.element, *item.style);
                narrowest(box.min);
                add(box.max);
                break;
            }
            case InlineItem::Kind::Table: {
                Intrinsic const box = table_intrinsic_widths(item.nodes, *item.style, item.element);
                narrowest(box.min);
                add(box.max);
                break;
            }
            case InlineItem::Kind::Control: {
                InlineEdges const edges = inline_edges(*item.style, 0);
                float const width = edges.margin_left + control_spec(*item.element, *item.style, 0).size.width
                    + edges.margin_right;
                narrowest(width);
                add(width);
                break;
            }
            }
        }
        // (A negative indent can leave the one long line shorter than a
        // later piece on a line of its own: the widest is never less than
        // the narrowest.)
        result.max = std::max({ result.max, line, result.min });
        return result;
    }

    // The intrinsic widths of an element's contents, inside its edges, held
    // by its min-width and max-width when those are lengths (a percentage
    // has no base in intrinsic sizing).
    // The min-width and max-width bounds when they are written as content
    // keywords. `clamp_width` cannot read those — it has no measure of the
    // content — so the callers that do hold the box's intrinsics apply them
    // afterwards, here. The keywords name a content size, so box-sizing
    // does not come into it.
    float clamp_content_bounds(ComputedStyle const& style, float width, Intrinsic const& intrinsic,
        float available) const
    {
        if (style.max_width.is_content_size())
            width = std::min(width,
                content_size_of(style.max_width, intrinsic.min, intrinsic.max, available));
        if (style.min_width.is_content_size())
            width = std::max(width,
                content_size_of(style.min_width, intrinsic.min, intrinsic.max, available));
        return std::max(0.0f, width);
    }

    // Whether either width bound is written as a content keyword, which is
    // what makes measuring the content worth its cost on a box whose own
    // width did not already ask for it.
    static bool has_content_bound(ComputedStyle const& style)
    {
        return style.min_width.is_content_size() || style.max_width.is_content_size();
    }

    // An element's intrinsic widths, kept for the rest of the layout, as
    // every engine keeps a box's min- and max-content sizes: flex and grid
    // containers ask for their items' again and again as they size them,
    // nested ones once per level, so a page of nested flex boxes asks
    // several times per element. What they
    // depend on besides the element is its style, the frame's writing mode
    // and the definite height measured in; a measurement that also feeds a
    // multi-column spanner, or one inside a closed details being laid out,
    // is not kept.
    Intrinsic intrinsic_widths(dom::Element const& element, ComputedStyle const& style) const
    {
        bool const keeps = spanner_sink == nullptr && details_shown == nullptr
            && !(settled_height_of && settled_height_of->first == &element);
        IntrinsicKey const key { &element, &style, frame_mode, measuring_height };
        if (keeps) {
            if (auto const found = intrinsic_kept.find(key); found != intrinsic_kept.end())
                return found->second;
            // Measured in an earlier layout of the page, nothing in the
            // element marked since (as the boxes kept, kept_box).
            if (keep_boxes && earlier_boxes) {
                if (auto const found = earlier_boxes->intrinsics.find(key); found != earlier_boxes->intrinsics.end()
                    && !marked_since(element, found->second.stamp)) {
                    intrinsic_kept.emplace(key, found->second.widths);
                    return found->second.widths;
                }
            }
        }
        Intrinsic const result = measure_intrinsic_widths(element, style);
        if (keeps)
            intrinsic_kept.emplace(key, result);
        return result;
    }

    Intrinsic measure_intrinsic_widths(dom::Element const& element, ComputedStyle const& style) const
    {
        ++t_census.intrinsics;
        CensusTimer const timed(&t_census.intrinsics_ms);
        Intrinsic result;
        if (css::GeneratedBox const* const box = generated_box_of(element, style)) {
            std::vector<InlineItem> items;
            std::u32string const text = decode_utf8(box->text);
            if (!text.empty())
                append_text(text, &style, items, &element);
            result = inline_intrinsic(items);
        } else {
            result = content_intrinsic_widths(element, style);
        }
        // These are content widths, so a border-box bound gives up its edges
        // (a percentage padding has no base here either, and reads as zero).
        float const edges = horizontal_edges_of(style, 0);
        if (style.max_width.kind == LengthPercent::Kind::Px) {
            float const bound = as_content_size(style, style.max_width.value, edges);
            result.max = std::min(result.max, bound);
            result.min = std::min(result.min, bound);
        }
        if (style.min_width.kind == LengthPercent::Kind::Px) {
            float const bound = as_content_size(style, style.min_width.value, edges);
            result.min = std::max(result.min, bound);
            result.max = std::max(result.max, bound);
        }
        return result;
    }

    // The content width a non-replaced box with an aspect ratio takes
    // from a definite height (css-sizing-4 §5.1): of the content boxes, or
    // of the border boxes under border-box. Nothing without both.
    static std::optional<float> ratio_width(ComputedStyle const& style, std::optional<float> containing_height)
    {
        if (style.aspect_ratio.ratio <= 0 || !style.width.is_auto())
            return std::nullopt;
        float const down = resolve(style.padding_top, 0) + resolve(style.padding_bottom, 0) + style.border_top.width
            + style.border_bottom.width;
        std::optional<float> const height = definite_height_of(style, containing_height, down);
        if (!height)
            return std::nullopt;
        if (!sizes_border_box(style))
            return *height * style.aspect_ratio.ratio;
        float const across = resolve(style.padding_left, 0) + resolve(style.padding_right, 0)
            + style.border_left.width + style.border_right.width;
        return std::max(0.0f, (*height + down) * style.aspect_ratio.ratio - across);
    }

    Intrinsic content_intrinsic_widths(dom::Element const& element, ComputedStyle const& style) const
    {
        // A spanner belongs to the multi-column container only through
        // boxes of its formatting context that hold no fixed boxes.
        struct SinkScope {
            Intrinsic*& sink;
            Intrinsic* saved;
            ~SinkScope() { sink = saved; }
        } sink_scope { spanner_sink, spanner_sink };
        if (spanner_sink && (establishes_bfc(style) || style.contains_fixed()))
            spanner_sink = nullptr;
        // Size containment across (css-contain-2 §3.2): the box is sized as
        // if it held nothing, or what contain-intrinsic-width says. A grid
        // with nothing in it still has its explicit tracks, which the grid
        // measures below with its items left out.
        if (std::optional<float> const contained = contained_width(style, &element);
            contained && (!is_grid_container(style) || intrinsic_given(style, &element, true, vertical_frame()))) {
            // An empty multi-column container still has its columns' gaps.
            if (style.multicol() && !intrinsic_given(style, &element, true, vertical_frame())) {
                int const count = std::max(1, style.column_count);
                float const gap = style.column_gap_normal ? style.font_size : resolve(style.column_gap, 0);
                float const gaps = static_cast<float>(count - 1) * gap;
                float const max = static_cast<float>(count) * style.column_width.value_or(0.0f) + gaps;
                // §3.4.1 with nothing inside: one empty column at the least
                // with a column width, else every column's gap.
                return { style.column_width ? 0.0f : gaps, max };
            }
            return { *contained, *contained };
        }
        if (shows_replaced(element)) {
            PageImage const image = image_for(element);
            std::optional<ReplacedSize> const size
                = replaced_size(element, style, image.bitmap.get(), image.density, 0, measuring_height, device_scale,
                    represents_nothing(element), css::is_vertical(frame_mode));
            float const width = size ? size->width : 0;
            return { width, width };
        }
        if (drawn_whole(element)) {
            // A control's size is its whole box, its padding and border in
            // it; what is asked for here is the content's, and whoever asked
            // puts the edges on again.
            float const width = std::max(0.0f, control_spec(element, style, 0).size.width - horizontal_edges_of(style, 0));
            return { width, width };
        }
        // A box with an aspect ratio and a definite height offers the
        // width that height makes, both ways (css-sizing-4 §5.1).
        if (std::optional<float> const width = ratio_width(style, measuring_height))
            return { *width, *width };
        // A box that reads at right angles to the frame offers its BLOCK
        // size across it, both ways (css-writing-modes-4 §7.3): what its
        // lines stack up to at the room they get.
        if (css::WritingMode const own = physical(&style)->writing_mode; own != frame_mode) {
            float const down_edges = resolve(style.padding_top, 0) + resolve(style.padding_bottom, 0)
                + style.border_top.width + style.border_bottom.width;
            float const extent
                = orthogonal_block_extent(element, own, definite_height_of(style, measuring_height, down_edges), 0);
            return { extent, extent };
        }
        // Its own definite height is the height its children measure in.
        float const vertical_edges = resolve(style.padding_top, 0) + resolve(style.padding_bottom, 0)
            + style.border_top.width + style.border_bottom.width;
        std::optional<float> own_definite = definite_height_of(style, measuring_height, vertical_edges);
        if (!own_definite && settled_height_of && settled_height_of->first == &element)
            own_definite = settled_height_of->second;
        MeasuringHeight const inside(measuring_height, own_definite);
        if (is_flex_container(style))
            return flex_intrinsic_widths(element, style);
        if (is_grid_container(style))
            return grid_intrinsic_widths(element, style);
        if (is_table_display(style.display) && !lays_out_contents(element)) {
            // The table's border box, less the edges block_intrinsic adds.
            std::vector<dom::Node const*> const children(dom::flat_children(element).begin(), dom::flat_children(element).end());
            Intrinsic const box = table_intrinsic_widths(children, style, &element);
            float const edges = resolve(style.padding_left, 0) + resolve(style.padding_right, 0)
                + style.border_left.width + style.border_right.width;
            return { std::max(0.0f, box.min - edges), std::max(0.0f, box.max - edges) };
        }
        std::vector<dom::Node const*> const children(dom::flat_children(element).begin(), dom::flat_children(element).end());
        if (style.multicol() && frame_mode == css::WritingMode::HorizontalTb && !lays_out_contents(element)) {
            // The spanners stand across the columns: their widths are the
            // container's own, not a column's.
            Intrinsic across;
            Intrinsic* const outer = spanner_sink;
            spanner_sink = &across;
            Intrinsic const content = nodes_intrinsic_widths(children, style, &element, false);
            spanner_sink = outer;
            // css-multicol-1 §3.4.1: a column is as wide as the content
            // asks, or the column width; the container holds column-count
            // of them (one when auto) and the gaps between. Its min-content
            // with a column width is one column, no wider than that width.
            int const count = std::max(1, style.column_count);
            float const gap = style.column_gap_normal ? style.font_size : resolve(style.column_gap, 0);
            float const gaps = static_cast<float>(count - 1) * gap;
            float const column = std::max(content.max, style.column_width.value_or(0.0f));
            float const max = static_cast<float>(count) * column + gaps;
            float const min = style.column_width ? std::min(content.min, *style.column_width)
                                                 : static_cast<float>(count) * content.min + gaps;
            return { std::max(std::min(min, max), across.min), std::max(max, across.max) };
        }
        return nodes_intrinsic_widths(children, style, &element, false);
    }

    // The intrinsic widths of a run of nodes laid out as a block container
    // — an element's children, or what an anonymous box holds — under
    // `style` (the container's; `owner` is it, when it is an element).
    Intrinsic nodes_intrinsic_widths(std::vector<dom::Node const*> const& children, ComputedStyle const& style,
        dom::Element const* owner, bool anonymous) const
    {
        // text-indent lengthens the block's first line, which the first run
        // of inline content opens; a percentage measures nothing here.
        float indent_owed = resolve(style.text_indent, 0);
        std::vector<InlineItem> pending;
        // The owner's generated boxes: a block-level one stands by itself,
        // as layout_block has it; any other joins the lines.
        css::GeneratedBox const* const before = owner && !anonymous ? before_of(&style) : nullptr;
        css::GeneratedBox const* const after = owner && !anonymous ? after_of(&style) : nullptr;
        auto const stands_alone = [](css::GeneratedBox const* box) { return box && is_block_level(box->style); };
        if (!contains_block_in(children) && !stands_alone(before) && !stands_alone(after)) {
            collect_inline_nodes(children, owner, &style, pending, anonymous);
            apply_first_letter(pending, style);
            return inline_intrinsic(pending, indent_owed, &style);
        }
        Intrinsic result;
        // A generated block's widths seen from outside: its written width,
        // else its text's, held to its own bounds, plus its edges.
        auto const generated_block = [&](css::GeneratedBox const& box) {
            ComputedStyle const& own = box.style;
            if (own.out_of_flow())
                return;
            float const inner_edges = resolve(own.padding_left, 0) + resolve(own.padding_right, 0) + own.border_left.width
                + own.border_right.width;
            float const edges = resolve(own.margin_left, 0) + resolve(own.margin_right, 0) + inner_edges;
            Intrinsic inner;
            float const down_edges = resolve(own.padding_top, 0) + resolve(own.padding_bottom, 0) + own.border_top.width
                + own.border_bottom.width;
            std::optional<float> const tall
                = own.aspect_ratio.ratio > 0 ? definite_height_of(own, measuring_height, down_edges) : std::nullopt;
            if (!own.width.is_auto() && own.width.kind == LengthPercent::Kind::Px) {
                float const content = sizes_border_box(own) ? std::max(0.0f, own.width.value - inner_edges) : own.width.value;
                inner = { content, content };
            } else if (tall) {
                // The width its ratio makes of a definite height (css-sizing-4 §5.1).
                float const content = sizes_border_box(own)
                    ? std::max(0.0f, (*tall + down_edges) * own.aspect_ratio.ratio - inner_edges)
                    : *tall * own.aspect_ratio.ratio;
                inner = { content, content };
            } else {
                std::vector<InlineItem> items;
                std::u32string const text = decode_utf8(box.text);
                if (!text.empty())
                    append_text(text, &own, items, owner);
                inner = inline_intrinsic(items, 0, &own);
            }
            result.min = std::max(result.min, clamp_width(own, inner.min, 0, inner_edges) + edges);
            result.max = std::max(result.max, clamp_width(own, inner.max, 0, inner_edges) + edges);
        };
        if (stands_alone(before))
            generated_block(*before);
        else if (before)
            append_generated(*before, *owner, pending);
        bool first_letter_owed = style.first_letter != nullptr;
        auto const flush = [&] {
            if (first_letter_owed && apply_first_letter(pending, style))
                first_letter_owed = false;
            // The first run that puts anything on a line is the first line.
            bool const opens = result.min == 0 && result.max == 0 && !pending.empty();
            Intrinsic const run = inline_intrinsic(pending, indent_owed, opens ? &style : nullptr);
            if (!pending.empty())
                indent_owed = 0;
            result.min = std::max(result.min, run.min);
            result.max = std::max(result.max, run.max);
            pending.clear();
        };
        // The same walk as layout: inline content gathers, a block at any
        // depth through inline boxes counts on its own, and a run of table
        // parts counts as the anonymous table around it.
        std::function<void(std::vector<dom::Node const*> const&, dom::Element const*, ComputedStyle const&)> walk;
        walk = [&](std::vector<dom::Node const*> const& nodes, dom::Element const* parent_element,
                   ComputedStyle const& parent_style) {
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                dom::Node const* child = nodes[i];
                if (hidden_by_details(*child))
                    continue;
                if (child->is_text()) {
                    std::u32string const text = decode_utf8(static_cast<dom::Text const*>(child)->data);
                    if (!text.empty())
                        append_text(text, text_style(*child, &parent_style), pending, parent_element, child);
                    continue;
                }
                if (!child->is_element())
                    continue;
                auto const& child_element = static_cast<dom::Element const&>(*child);
                ComputedStyle const* child_style = style_of(child_element);
                if (!child_style || child_style->display == Display::None)
                    continue;
                if (is_contents(*child_style) && !holds_only_table_parts(child_element)) {
                    // Its boxes measure where it stands; a generated one
                    // counts as the text it holds.
                    if (css::GeneratedBox const* const own_before = before_of(child_style))
                        append_generated(*own_before, child_element, pending);
                    std::vector<dom::Node const*> const grandchildren(dom::flat_children(child_element).begin(),
                        dom::flat_children(child_element).end());
                    walk(grandchildren, &child_element, *child_style);
                    if (css::GeneratedBox const* const own_after = after_of(child_style))
                        append_generated(*own_after, child_element, pending);
                    continue;
                }
                if (child_style->out_of_flow() && !is_contents(*child_style))
                    continue; // takes no room in the flow
                if (is_table_internal(child_style->display) || is_contents(*child_style)) {
                    std::vector<dom::Node const*> const run = table_run(nodes, i);
                    flush();
                    ComputedStyle const& anonymous_table = anonymous_style(parent_style, Display::Table);
                    Intrinsic const box = table_intrinsic_widths(run, anonymous_table, parent_element);
                    result.min = std::max(result.min, box.min);
                    result.max = std::max(result.max, box.max);
                    continue;
                }
                if (is_floating(*child_style) || !is_block_level(*child_style)) {
                    if (splits_around_blocks(child_element, *child_style)) {
                        std::vector<dom::Node const*> const grandchildren(dom::flat_children(child_element).begin(),
                            dom::flat_children(child_element).end());
                        walk(grandchildren, &child_element, *child_style);
                    } else {
                        collect_inline_element(child_element, *child_style, pending);
                    }
                    continue;
                }
                flush();
                Intrinsic const box = block_intrinsic(child_element, *child_style);
                if (spanner_sink && child_style->column_span_all && !child_style->out_of_flow()) {
                    spanner_sink->min = std::max(spanner_sink->min, box.min);
                    spanner_sink->max = std::max(spanner_sink->max, box.max);
                    continue;
                }
                result.min = std::max(result.min, box.min);
                result.max = std::max(result.max, box.max);
            }
        };
        walk(children, owner, style);
        if (after && !stands_alone(after))
            append_generated(*after, *owner, pending);
        flush();
        if (stands_alone(after))
            generated_block(*after);
        return result;
    }

    // A run of table parts starting at `from`: consecutive siblings that
    // are table-internal boxes, with the blank text between them; `from`
    // moves to the run's last node.
    std::vector<dom::Node const*> table_run(std::vector<dom::Node const*> const& nodes, std::size_t& from) const
    {
        std::vector<dom::Node const*> run;
        std::size_t last = from;
        for (std::size_t j = from; j < nodes.size(); ++j) {
            dom::Node const* node = nodes[j];
            if (node->is_text()) {
                bool blank = true;
                for (char const c : static_cast<dom::Text const*>(node)->data)
                    blank = blank && (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f');
                if (!blank)
                    break;
                run.push_back(node);
                continue;
            }
            if (!node->is_element())
                continue;
            ComputedStyle const* style = style_of(static_cast<dom::Element const&>(*node));
            if (!style || style->display == Display::None) {
                run.push_back(node);
                continue;
            }
            if (!is_table_internal(style->display)
                && !holds_only_table_parts(static_cast<dom::Element const&>(*node)))
                break;
            run.push_back(node);
            last = j;
        }
        while (!run.empty() && run.back()->is_text())
            run.pop_back();
        from = last;
        return run;
    }

    // A block's intrinsic widths seen from outside: its width when written
    // in px, else its contents', held to its own minimum and maximum — the
    // box as it would be sized (css-sizing-3 §5.2) — plus its horizontal
    // edges (percentages count as zero here, and a percentage bound as none).
    Intrinsic block_intrinsic(dom::Element const& element, ComputedStyle const& style) const
    {
        float const margins = resolve(style.margin_left, 0) + resolve(style.margin_right, 0);
        float const inner_edges = resolve(style.padding_left, 0) + resolve(style.padding_right, 0)
            + style.border_left.width + style.border_right.width;
        float const edges = margins + inner_edges;
        auto const held = [&](float content) { return clamp_width(style, content, 0, inner_edges); };
        if (!style.width.is_auto() && style.width.kind == LengthPercent::Kind::Px) {
            // Under border-box the written width already holds the padding and
            // the borders; only the margins go outside it.
            float const content = sizes_border_box(style) ? std::max(0.0f, style.width.value - inner_edges)
                                                          : style.width.value;
            float const outer = held(content) + edges;
            return { outer, outer };
        }
        Intrinsic const inner = intrinsic_widths(element, style);
        // A box told to be its own narrowest or widest contributes that one
        // size both ways: it will not be any other width whatever room its
        // parent has. fit-content contributes the pair unchanged.
        if (style.width.kind == LengthPercent::Kind::MinContent)
            return { held(inner.min) + edges, held(inner.min) + edges };
        if (style.width.kind == LengthPercent::Kind::MaxContent)
            return { held(inner.max) + edges, held(inner.max) + edges };
        return { held(inner.min) + edges, held(inner.max) + edges };
    }

    // A float's horizontal measure in a containing block this wide: its
    // width as written, else shrink-to-fit — the larger of its narrowest
    // content and the room available, but no wider than its content wants.
    struct FloatWidth {
        float margin_left = 0;
        float margin_right = 0;
        float border_box = 0;
        std::optional<float> shrink; // the content width, when auto
        float outer() const { return margin_left + border_box + margin_right; }
    };

    FloatWidth float_width(dom::Element const& element, ComputedStyle const& style,
        float containing_width) const
    {
        FloatWidth result;
        result.margin_left = resolve(style.margin_left, containing_width);
        result.margin_right = resolve(style.margin_right, containing_width);
        float const edges = resolve(style.padding_left, containing_width)
            + resolve(style.padding_right, containing_width) + style.border_left.width
            + style.border_right.width;
        if (style.width.is_auto()) {
            Intrinsic const intrinsic = intrinsic_widths(element, style);
            float const available = std::max(0.0f,
                containing_width - result.margin_left - result.margin_right - edges);
            // auto here IS fit-content, so a written keyword only changes
            // the answer when it asks for one of the two extremes.
            float const preferred = style.width.is_content_size()
                ? content_size_of(style.width, intrinsic.min, intrinsic.max, available)
                : std::min(std::max(intrinsic.min, available), intrinsic.max);
            result.shrink = clamp_content_bounds(style,
                clamp_width(style, preferred, containing_width, edges), intrinsic, available);
            result.border_box = *result.shrink + edges;
        } else {
            result.border_box = clamp_width(style,
                                    as_content_size(style, resolve(style.width, containing_width), edges),
                                    containing_width, edges)
                + edges;
        }
        return result;
    }

    // What shape-outside makes of a float laid out as `box` (css-shapes-1 §6).
    std::shared_ptr<FloatOutline const> float_outline(ComputedStyle const& style, FloatBox const& outer, Box const& box,
        float containing_width) const
    {
        css::ShapeOutside const& given = *style.shape_outside;
        auto outline = std::make_shared<FloatOutline>();
        outline->margin = std::max(0.0f, resolve(given.margin, containing_width));
        using Reference = css::ClipPath::Box;
        // The reference box, in the frame the page is laid out in.
        auto const reference = [&](Reference which) {
            if (which == Reference::Margin)
                return paint::ShapeBox { outer.left, outer.top, outer.right - outer.left, std::max(0.0f, outer.bottom - outer.top) };
            paint::ShapeBox at { box.x, box.y, box.width, box.height };
            auto const inset = [&](float left, float top, float right, float bottom) {
                at.x += left;
                at.y += top;
                at.width = std::max(0.0f, at.width - left - right);
                at.height = std::max(0.0f, at.height - top - bottom);
            };
            if (which != Reference::Border)
                inset(style.border_left.width, style.border_top.width, style.border_right.width, style.border_bottom.width);
            if (which == Reference::Content)
                inset(resolve(style.padding_left, containing_width), resolve(style.padding_top, containing_width),
                    resolve(style.padding_right, containing_width), resolve(style.padding_bottom, containing_width));
            return at;
        };
        if (!given.shape) {
            // A picture stretched over the content box, whose pixels past the
            // threshold are the shape (§6.2).
            paint::ShapeBox const at = reference(Reference::Content);
            auto const found = css_images && !given.image.url.empty() ? css_images->find(given.image.url) : BackgroundImages::const_iterator {};
            bool const pictured = css_images && !given.image.url.empty() && found != css_images->end() && found->second;
            int const columns = std::clamp(static_cast<int>(std::ceil(at.width)), 0, 8192);
            int const lines = std::clamp(static_cast<int>(std::ceil(at.height)), 0, 8192);
            if ((!pictured && !given.image.gradient) || columns == 0 || lines == 0)
                return pictured || given.image.gradient ? outline : nullptr;
            Bitmap drawn(columns, lines, Color::rgba(0, 0, 0, 0));
            if (pictured)
                drawn.draw_scaled(*found->second, Rect { 0, 0, columns, lines });
            else
                paint::draw_gradient(drawn, *given.image.gradient, at.width, at.height);
            float const limit = given.threshold * 255.0f;
            for (int row = 0; row < lines; ++row) {
                int first = -1;
                int last = -1;
                for (int column = 0; column < columns; ++column) {
                    if (static_cast<float>(drawn.pixel(column, row).a) > limit) {
                        first = first < 0 ? column : first;
                        last = column;
                    }
                }
                if (first >= 0) {
                    auto const y = static_cast<float>(row);
                    outline->rows.push_back({ at.y + y, at.y + y + 1, at.x + static_cast<float>(first), at.x + static_cast<float>(last) + 1 });
                }
            }
            return outline;
        }
        css::ClipPath const& shape = *given.shape;
        paint::ShapeBox const at = reference(shape.box);
        bool even_odd = false;
        if (shape.shape == css::ClipPath::Shape::Box) {
            // The box's own corners: border-radius less what lies inside, or
            // grown by the margin (§6.1's margin-box).
            if (!style.rounded()) {
                outline->polygons = paint::clip_outline(shape, at, even_odd);
                return outline;
            }
            css::ClipPath corners;
            corners.shape = css::ClipPath::Shape::Inset;
            css::CornerRadius const* const radii[] = { &style.border_top_left_radius, &style.border_top_right_radius,
                &style.border_bottom_right_radius, &style.border_bottom_left_radius };
            float across[4];
            float down[4];
            for (std::size_t i = 0; i < 4; ++i) {
                across[i] = std::max(0.0f, resolve(radii[i]->x, box.width));
                down[i] = std::max(0.0f, resolve(radii[i]->y, box.height));
            }
            // Corners too big for the box shrink together (css-backgrounds-3 §4.5).
            float shrink = 1;
            auto const fit = [&shrink](float size, float a, float b) {
                if (a + b > size && a + b > 0)
                    shrink = std::min(shrink, size / (a + b));
            };
            fit(box.width, across[0], across[1]);
            fit(box.width, across[3], across[2]);
            fit(box.height, down[0], down[3]);
            fit(box.height, down[1], down[2]);
            float const gone[4] = { at.x - box.x, at.y - box.y, box.x + box.width - at.x - at.width, box.y + box.height - at.y - at.height };
            auto const corner = [](float radius, float inset) {
                if (inset >= 0)
                    return std::max(0.0f, radius - inset);
                // Grown outwards: a corner sharper than the growth stays sharp
                // in proportion.
                float const by = -inset;
                float const ratio = radius / by;
                return radius <= 0 ? 0.0f : ratio < 1 ? radius + by * (1 + (ratio - 1) * (ratio - 1) * (ratio - 1)) : radius + by;
            };
            for (std::size_t i = 0; i < 4; ++i) {
                bool const right = i == 1 || i == 2;
                bool const bottom = i >= 2;
                corners.radii[i * 2] = LengthPercent::px(corner(across[i] * shrink, gone[right ? 2 : 0]));
                corners.radii[i * 2 + 1] = LengthPercent::px(corner(down[i] * shrink, gone[bottom ? 3 : 1]));
            }
            outline->polygons = paint::clip_outline(corners, at, even_odd);
            return outline;
        }
        if (!css::is_vertical(frame_mode)) {
            outline->polygons = paint::clip_outline(shape, at, even_odd);
            return outline;
        }
        // A shape is written in the page's axes: drawn there against a box
        // that wide and high, then turned into the frame.
        bool const left = css::blocks_run_left(frame_mode);
        bool const up = css::inline_runs_up(frame_mode);
        outline->polygons = paint::clip_outline(shape, paint::ShapeBox { 0, 0, at.height, at.width }, even_odd);
        for (svg::Polygon& polygon : outline->polygons) {
            for (svg::Point& point : polygon) {
                svg::Point const page = point;
                point.x = at.x + (up ? at.width - page.y : page.y);
                point.y = at.y + (left ? at.height - page.x : page.x);
            }
        }
        return outline;
    }

    // Lays out a floated box and places it at or below `y`, against the
    // containing block's content edges [x0, x1] and beside the floats already
    // there; its box joins `parent`.
    void place_float(dom::Element const& element, ComputedStyle const& style, float x0, float x1,
        float y, int list_depth, FloatContext& floats, Box& parent, bool cb_rtl,
        std::optional<float> containing_height) const
    {
        float const containing_width = x1 - x0;
        FloatWidth const width = float_width(element, style, containing_width);
        float const margin_top = resolve(style.margin_top, containing_width);
        float const margin_bottom = resolve(style.margin_bottom, containing_width);

        // No higher than any earlier float, below what its own clear names,
        // then down until it fits beside the floats at that height.
        for (FloatBox const& box : floats.floats)
            y = std::max(y, box.top);
        y = floats.cleared_y(style.clear, y);
        FloatContext::Band band = floats.band_at(y, x0, x1);
        while (width.outer() > band.right - band.left) {
            std::optional<float> const next = floats.next_bottom(y);
            if (!next)
                break; // nothing to wait for: it overflows here
            y = *next;
            band = floats.band_at(y, x0, x1);
        }
        bool const is_left = style.floating == css::Float::Left;
        float const outer_left = is_left ? band.left : band.right - width.outer();
        BlockOptions options;
        options.content_width = width.shrink;
        options.zero_auto_margins = true;
        // A percentage height resolves against the containing block height,
        // as for any block child.
        options.containing_height = containing_height;
        Box box = layout_block(element, style, outer_left, y + margin_top, containing_width,
            list_depth, floats, options);
        FloatBox placed { outer_left, outer_left + width.outer(), y, box.y + box.height + margin_bottom, is_left };
        if (style.shape_outside && style.shape_outside->wraps())
            placed.outline = float_outline(style, placed, box, containing_width);
        floats.floats.push_back(std::move(placed));
        box.floating = true;
        mark_positioned(box, style, containing_width, cb_rtl); // a relative float paints in the positioned layer
        parent.children.push_back(std::move(box));
    }

    // --- Flexbox ----------------------------------------------------------------

    struct FlexItem {
        dom::Element const* element = nullptr; // null: an anonymous item of the container's own text
        ComputedStyle const* style = nullptr; // the element's; the container's for an anonymous item
        std::vector<InlineItem> inline_items; // an anonymous or generated item's content
        // A ::before or ::after box of the container (element is then the
        // container, style the box's own): its edges and sizes are its own,
        // its content the text.
        css::GeneratedBox const* generated = nullptr;
        float margin_start = 0; // along the main axis
        float margin_end = 0;
        float margin_cross_start = 0;
        float margin_cross_end = 0;
        // An auto margin takes the room a line has left over before
        // justify-content or the item's own alignment gets a say
        // (css-flexbox-1 §8.1): it is what pushes one item to the far end.
        bool auto_start = false;
        bool auto_end = false;
        bool auto_cross_start = false;
        bool auto_cross_end = false;
        float edges_main = 0; // padding and border along the main axis
        float edges_cross = 0;
        float grow = 0;
        float shrink = 1;
        float base = 0; // the flex base size: the content main size to start from
        float minimum = 0; // the minimum main size: min-width/height, else the content's narrowest
        std::optional<float> maximum; // the maximum main size, when max-width/height says
        float hypothetical = 0; // the base size, clamped
        float main = 0; // the content main size, once resolved
        float cross = 0; // the content cross size, once known
        bool cross_is_auto = true;
        bool frozen = false;
        // Baseline alignment (css-flexbox-1 §8.3): the item shares its line's
        // baseline, `baseline_shift` past where its group starts, the group
        // packed to the line's cross end when its lines stack leftwards.
        bool baseline_shares = false;
        bool baseline_from_end = false;
        float baseline_shift = 0;
        int order = 0;

        float outer_main() const { return margin_start + edges_main + main + margin_end; }
        float outer_cross() const { return margin_cross_start + edges_cross + cross + margin_cross_end; }
    };

    // How an item sits across its line: its own align-self, else the
    // container's align-items.
    static css::AlignItems item_alignment(FlexItem const& item, ComputedStyle const& container)
    {
        css::AlignItems const alignment = !item.element || item.style->align_self == css::AlignItems::Auto
            ? container.align_items
            : item.style->align_self;
        // normal is stretch on a flex line.
        return alignment == css::AlignItems::Normal ? css::AlignItems::Stretch : alignment;
    }

    // A flex or grid item's content height when laid out `width` wide,
    // from a scratch layout: an anonymous item (no element) is its lines, a
    // generated box (element = the container, style = the box's) its text.
    float measure_item_height(dom::Element const* element, ComputedStyle const& s,
        std::vector<InlineItem> const& inline_items, css::GeneratedBox const* generated, float width,
        float containing_width, int list_depth) const
    {
        FloatContext scratch_floats;
        if (!element) {
            Box scratch;
            return layout_lines(inline_items, s, 0, 0, width, scratch, scratch_floats, list_depth);
        }
        if (generated) {
            Box const box = layout_generated_block(*generated, *element, 0, 0, containing_width,
                scratch_floats, width);
            float const vertical_edges = resolve(s.padding_top, containing_width)
                + resolve(s.padding_bottom, containing_width) + s.border_top.width + s.border_bottom.width;
            return std::max(0.0f, box.height - vertical_edges);
        }
        auto const key = std::make_tuple(element, width, containing_width, list_depth);
        if (auto const it = measured_heights.find(key); it != measured_heights.end())
            return it->second;
        BlockOptions options;
        options.content_width = width;
        options.zero_auto_margins = true;
        options.own_context = true;
        Box const box = layout_block(*element, s, 0, 0, containing_width, list_depth, scratch_floats,
            options);
        float const vertical_edges = resolve(s.padding_top, containing_width)
            + resolve(s.padding_bottom, containing_width) + s.border_top.width + s.border_bottom.width;
        float const height = std::max(0.0f, box.height - vertical_edges);
        measured_heights.emplace(key, height);
        return height;
    }


    // Where an item's first baseline falls below the top of its border box,
    // laid out at the width it is going to have. Nothing answers when the
    // item makes no line at all — an empty box has no baseline of its own,
    // and css-align-3 §9.3 aligns it by its start edge instead.
    std::optional<float> measure_item_baseline(dom::Element const* element, ComputedStyle const& s,
        std::vector<InlineItem> const& inline_items, float width, float containing_width,
        int list_depth) const
    {
        FloatContext scratch_floats;
        if (!element) {
            Box scratch;
            layout_lines(inline_items, s, 0, 0, width, scratch, scratch_floats, list_depth);
            return scratch.first_baseline;
        }
        BlockOptions options;
        options.content_width = width;
        options.zero_auto_margins = true;
        options.own_context = true;
        Box const box = layout_block(*element, s, 0, 0, containing_width, list_depth, scratch_floats,
            options);
        return box.first_baseline;
    }
    // Whether a container in this frame aligns its items by their central
    // baseline: down the page with the glyphs turned or stood up — not
    // sideways — the dominant baseline is the central one
    // (css-writing-modes-4 §4.2), as the lines themselves use.
    bool aligns_by_central(ComputedStyle const& container) const
    {
        return (frame_mode == css::WritingMode::VerticalRl || frame_mode == css::WritingMode::VerticalLr)
            && container.text_orientation != css::TextOrientation::Sideways;
    }

    // An item's alignment baseline from its border box's block start, given
    // the alphabetic one its first line reports (or none) and its border
    // box's block size: the central baseline where the container aligns by
    // it — half of what the item's font's ascent exceeds its descent by
    // towards the line's over side, which is the block end in vertical-lr
    // — and, with no line, the synthesized one: the border box's middle, or
    // its line-under edge.
    float item_alignment_baseline(std::optional<float> alphabetic, ComputedStyle const& item_style,
        ComputedStyle const& container, float border_box) const
    {
        bool const central = aligns_by_central(container);
        if (!alphabetic)
            return central ? border_box / 2.0f : line_over_at_block_start(frame_mode) ? border_box : 0.0f;
        if (!central)
            return *alphabetic;
        text::FaceMetrics const metrics = fonts_for(item_style).primary().metrics(item_style.font_size);
        float const half = (metrics.ascent - metrics.descent) / 2.0f;
        return line_over_at_block_start(frame_mode) ? *alphabetic - half : *alphabetic + half;
    }

    // Where an item's first line's baseline stands across the page — the x
    // of the alphabetic baseline of a vertical item's first line, from the
    // left of its margin box — laid out at the content width it is going to
    // have; nothing when it makes no vertical line. Its first line is the
    // leftmost where its lines stack rightwards, the rightmost otherwise.
    std::optional<float> measure_item_vertical_baseline(dom::Element const& element, ComputedStyle const& s,
        float width, float containing_width, int list_depth, bool lines_stack_left) const
    {
        FloatContext scratch_floats;
        BlockOptions options;
        options.content_width = width;
        options.zero_auto_margins = true;
        options.own_context = true;
        Box const box = layout_block(element, s, 0, 0, containing_width, list_depth, scratch_floats, options);
        std::optional<float> found;
        auto const walk = [&](auto const& self, Box const& fragment) -> void {
            for (TextRun const& run : fragment.runs) {
                if (!css::is_vertical(run.mode) || !run.swapped)
                    continue;
                if (!found || (lines_stack_left ? run.baseline_y > *found : run.baseline_y < *found))
                    found = run.baseline_y;
            }
            for (Box const& child : fragment.children)
                self(self, child);
        };
        walk(walk, box);
        return found;
    }

    float measure_item_height(FlexItem const& item, float width, float containing_width,
        int list_depth) const
    {
        return measure_item_height(item.element, *item.style, item.inline_items, item.generated, width,
            containing_width, list_depth);
    }

    // A flex or grid item with a z-index paints in that order among its
    // container's positioned boxes, positioned itself or not.
    static void mark_item_layer(Box& box, ComputedStyle const& style)
    {
        if (style.positioned() || !style.z_index)
            return;
        box.positioned = true;
        box.z_index = *style.z_index;
        box.stacking_context = true;
    }

    // Lays an item out at its settled sizes, its margin box at (x, y).
    void place_flex_item(FlexItem const& item, bool horizontal, float x, float y,
        float containing_width, int list_depth, Box& parent, bool cb_rtl) const
    {
        float const content_w = horizontal ? item.main : item.cross;
        float const content_h = horizontal ? item.cross : item.main;
        FloatContext scratch_floats;
        if (!item.element) {
            Box box;
            box.x = x;
            box.y = y;
            box.width = content_w;
            box.height = content_h;
            (void)layout_lines(item.inline_items, *item.style, x, y, content_w, box, scratch_floats,
                list_depth);
            parent.children.push_back(std::move(box));
            return;
        }
        float const margin_top = horizontal ? item.margin_cross_start : item.margin_start;
        // The leading margin down the page is added here; the one across
        // it is added by the block below, out of the item's own style — so
        // only what an auto margin took beyond what was written has to be
        // carried in.
        float const lead_left = horizontal ? item.margin_start : item.margin_cross_start;
        float const lead_extra = lead_left - resolve(item.style->margin_left, containing_width);
        if (item.generated) {
            parent.children.push_back(layout_generated_block(*item.generated, *item.element,
                x + lead_extra, y + margin_top, containing_width, scratch_floats, content_w,
                content_h));
            return;
        }
        BlockOptions options;
        options.content_width = content_w;
        options.content_height = content_h;
        options.zero_auto_margins = true;
        options.own_context = true;
        inside_item_marker(*item.style, options);
        Box box = layout_block(*item.element, *item.style, x + lead_extra, y + margin_top,
            containing_width, list_depth, scratch_floats, options);
        hang_item_marker(box, *item.style, *item.element);
        mark_positioned(box, *item.style, containing_width, cb_rtl);
        mark_item_layer(box, *item.style);
        parent.children.push_back(std::move(box));
    }

    // A flex container's intrinsic widths: a row adds its items up, a
    // column takes the widest; a wrapping row can break between items.
    Intrinsic flex_intrinsic_widths(dom::Element const& element, ComputedStyle const& style) const
    {
        bool const row = style.flex_direction == css::FlexDirection::Row
            || style.flex_direction == css::FlexDirection::RowReverse;
        bool const wrap = style.flex_wrap != css::FlexWrap::NoWrap;
        Intrinsic result;
        std::size_t count = 0;
        auto const take = [&](Intrinsic const& box) {
            if (row) {
                float const gap = count > 0 ? resolve(style.column_gap, 0) : 0.0f;
                result.max += gap + box.max;
                if (wrap)
                    result.min = std::max(result.min, box.min);
                else
                    result.min += gap + box.min;
            } else {
                result.max = std::max(result.max, box.max);
                result.min = std::max(result.min, box.min);
            }
            ++count;
        };
        std::vector<InlineItem> pending;
        auto const flush = [&] {
            for (InlineItem const& item : pending) {
                if (is_inline_content(item)) {
                    take(inline_intrinsic(pending));
                    break;
                }
            }
            pending.clear();
        };
        // The generated boxes count as text at either end (their own edges aside),
        // unless out of the flow, where they take no room.
        // A display: contents child's boxes are items where it stands.
        std::function<void(dom::Element const&, ComputedStyle const&)> items_of;
        items_of = [&](dom::Element const& parent, ComputedStyle const& parent_style) {
            if (css::GeneratedBox const* const before = before_of(&parent_style); before && !before->style.out_of_flow())
                append_generated(*before, parent, pending);
            for (dom::Node const* child : dom::flat_children(parent)) {
                if (hidden_by_details(*child))
                    continue;
                if (child->is_text()) {
                    std::u32string const text = decode_utf8(static_cast<dom::Text const*>(child)->data);
                    if (!text.empty())
                        append_text(text, &parent_style, pending, &parent, child);
                    continue;
                }
                if (!child->is_element())
                    continue;
                auto const& child_element = static_cast<dom::Element const&>(*child);
                ComputedStyle const* child_style = style_of(child_element);
                if (!child_style || child_style->display == Display::None)
                    continue;
                if (is_contents(*child_style)) {
                    items_of(child_element, *child_style);
                    continue;
                }
                // An absolutely positioned child is no flex item and takes
                // no room in the container (css-flexbox-1 §4.1).
                if (child_style->out_of_flow())
                    continue;
                flush();
                take(block_intrinsic(child_element, *child_style));
            }
            if (css::GeneratedBox const* const after = after_of(&parent_style); after && !after->style.out_of_flow())
                append_generated(*after, parent, pending);
        };
        items_of(element, style);
        flush();
        return result;
    }

    // --- Tables -------------------------------------------------------------------

    // What the width algorithm needs from a table: its structure, the
    // gutters and edges, and the cells' measures. Shared by the layout and
    // the intrinsic widths.
    struct TableSetup {
        table::Structure structure;
        table::WidthInput input;
        float spacing_h = 0;
        float spacing_v = 0;
        float edges_left = 0; // the table box's border and padding, each side
        float edges_right = 0;
        float edges_top = 0;
        float edges_bottom = 0;
        // The collapsing border model: what won at every segment of every
        // grid line, and the half of it each cell takes at each of its
        // four edges. Both are empty in the separated model.
        bool collapse = false;
        table::CollapsedBorders collapsed;
        struct CellEdges {
            float left = 0;
            float top = 0;
            float right = 0;
            float bottom = 0;
        };
        std::vector<CellEdges> cell_edges;
        // The table box's own style, its outer borders halved, once the
        // boxes have been handed what they draw.
        ComputedStyle const* box_style = nullptr;
    };

    static float cell_horizontal_edges(ComputedStyle const& s, float base)
    {
        return resolve(s.padding_left, base) + resolve(s.padding_right, base) + s.border_left.width
            + s.border_right.width;
    }

    static float cell_vertical_edges(ComputedStyle const& s, float base)
    {
        return resolve(s.padding_top, base) + resolve(s.padding_bottom, base) + s.border_top.width
            + s.border_bottom.width;
    }

    // The collapsing model: every box's borders at a grid line collapse
    // into one (§17.6.2.1 picks it), the line runs down the middle of the
    // winner, and each box on either side keeps half. A cell that spans
    // takes the widest segment along each of its edges. The table's own
    // edge is the outer half of the border on its outermost line, and it
    // has no padding.
    void collapse_table_borders(TableSetup& setup, ComputedStyle const& style) const
    {
        table::Structure const& structure = setup.structure;
        setup.collapsed = table::collapse_borders(structure, style);
        table::CollapsedBorders const& borders = setup.collapsed;
        int const rows = borders.rows;
        int const columns = borders.columns;
        setup.cell_edges.assign(structure.cells.size(), TableSetup::CellEdges {});
        for (std::size_t i = 0; i < structure.cells.size(); ++i) {
            table::Cell const& cell = structure.cells[i];
            if (cell.anonymous())
                continue;
            int const first_row = cell.row;
            int const last_row = std::min(cell.row + cell.row_span, rows);
            int const first_column = cell.column;
            int const last_column = std::min(cell.column + cell.column_span, columns);
            TableSetup::CellEdges& edges = setup.cell_edges[i];
            edges.top = borders.widest_horizontal(first_row, first_column, last_column) / 2;
            edges.bottom = borders.widest_horizontal(last_row, first_column, last_column) / 2;
            edges.left = borders.widest_vertical(first_column, first_row, last_row) / 2;
            edges.right = borders.widest_vertical(last_column, first_row, last_row) / 2;
        }
        setup.edges_left = borders.widest_vertical(0, 0, rows) / 2;
        setup.edges_right = borders.widest_vertical(columns, 0, rows) / 2;
        setup.edges_top = borders.widest_horizontal(0, 0, columns) / 2;
        setup.edges_bottom = borders.widest_horizontal(rows, 0, columns) / 2;
    }

    static float collapsed_horizontal_edges(TableSetup const& setup, table::Cell const& cell,
        ComputedStyle const& s)
    {
        auto const at = static_cast<std::size_t>(&cell - setup.structure.cells.data());
        TableSetup::CellEdges const& edges = setup.cell_edges[at];
        return resolve(s.padding_left, 0) + resolve(s.padding_right, 0) + edges.left + edges.right;
    }

    // Hands every box of a collapsed table the border it actually draws:
    // each cell half of the winner at each of its edges, the table box
    // the outer half of its outermost lines, and the rows, groups and
    // columns nothing at all — what was theirs the cells now draw.
    void rewrite_collapsed_styles(TableSetup& setup, ComputedStyle const& style) const
    {
        table::Structure& structure = setup.structure;
        table::CollapsedBorders const& borders = setup.collapsed;
        int const rows = borders.rows;
        int const columns = borders.columns;
        auto const set = [](css::BorderSide& side, float width, table::CollapsedEdge const& edge) {
            side.width = width;
            side.color = edge.color;
            side.current_color = false;
            side.style = width > 0 && edge.drawn ? edge.style : css::BorderStyle::None;
        };
        for (std::size_t i = 0; i < structure.cells.size(); ++i) {
            table::Cell& cell = structure.cells[i];
            if (cell.anonymous())
                continue;
            int const first_row = cell.row;
            int const last_row = std::min(cell.row + cell.row_span, rows);
            int const first_column = cell.column;
            int const last_column = std::min(cell.column + cell.column_span, columns);
            TableSetup::CellEdges const& edges = setup.cell_edges[i];
            std::shared_ptr<ComputedStyle> const copy = owned_copy(*cell.style);
            set(copy->border_top, edges.top, borders.edge_horizontal(first_row, first_column, last_column));
            set(copy->border_bottom, edges.bottom, borders.edge_horizontal(last_row, first_column, last_column));
            set(copy->border_left, edges.left, borders.edge_vertical(first_column, first_row, last_row));
            set(copy->border_right, edges.right, borders.edge_vertical(last_column, first_row, last_row));
            cell.style = copy.get();
        }
        auto const strip = [&](ComputedStyle const*& target, dom::Element const* element) {
            if (!element || !target)
                return;
            std::shared_ptr<ComputedStyle> const copy = owned_copy(*target);
            for (css::BorderSide* side : { &copy->border_top, &copy->border_right, &copy->border_bottom,
                     &copy->border_left })
                set(*side, 0, table::CollapsedEdge {});
            target = copy.get();
        };
        for (table::Row& row : structure.rows)
            strip(row.style, row.element);
        for (table::RowGroup& group : structure.groups)
            strip(group.style, group.element);
        for (table::Column& column : structure.columns)
            strip(column.style, column.element);
        for (table::ColumnGroup& group : structure.column_groups)
            strip(group.style, group.element);
        std::shared_ptr<ComputedStyle> const box = owned_copy(style);
        set(box->border_top, setup.edges_top, borders.edge_horizontal(0, 0, columns));
        set(box->border_bottom, setup.edges_bottom, borders.edge_horizontal(rows, 0, columns));
        set(box->border_left, setup.edges_left, borders.edge_vertical(0, 0, rows));
        set(box->border_right, setup.edges_right, borders.edge_vertical(columns, 0, rows));
        setup.box_style = box.get();
    }

    TableSetup table_setup(std::vector<dom::Node const*> const& children, ComputedStyle const& style,
        dom::Element const* owner, float containing_width) const
    {
        TableSetup setup;
        setup.structure = table::build_structure(children, style,
            [this](dom::Element const& element) { return style_of(element); });
        // In the collapsing model the gutters are gone and the table has no padding.
        bool const collapse = style.border_collapse == css::BorderCollapse::Collapse;
        setup.collapse = collapse;
        setup.spacing_h = collapse ? 0.0f : resolve(style.border_spacing_horizontal, 0);
        setup.spacing_v = collapse ? 0.0f : resolve(style.border_spacing_vertical, 0);
        if (collapse) {
            // Every box's borders at a grid line collapse into one, and
            // each box takes half of the winner at each edge it touches:
            // the two halves meet on the line and make the border whole
            // (§17.6.2). The table's own edge is the outer half.
            collapse_table_borders(setup, style);
        } else {
            setup.edges_left = style.border_left.width + resolve(style.padding_left, containing_width);
            setup.edges_right = style.border_right.width + resolve(style.padding_right, containing_width);
            setup.edges_top = style.border_top.width + resolve(style.padding_top, containing_width);
            setup.edges_bottom = style.border_bottom.width + resolve(style.padding_bottom, containing_width);
        }
        table::Structure const& structure = setup.structure;
        auto const n = static_cast<std::size_t>(structure.column_count);
        setup.input.columns.resize(n);
        setup.input.spacing = setup.spacing_h;
        setup.input.edges = setup.edges_left + setup.edges_right;
        for (table::Cell const& cell : structure.cells) {
            Intrinsic inner;
            float edges = 0;
            std::optional<float> fixed;
            std::optional<float> percent;
            if (cell.anonymous()) {
                inner = nodes_intrinsic_widths(cell.nodes, *cell.style, owner, true);
            } else {
                inner = intrinsic_widths(*cell.element, *cell.style);
                edges = collapse ? collapsed_horizontal_edges(setup, cell, *cell.style)
                                 : cell_horizontal_edges(*cell.style, 0);
                LengthPercent const& width = cell.style->width;
                if (width.kind == LengthPercent::Kind::Px)
                    fixed = width.value + edges;
                else if (width.kind == LengthPercent::Kind::Percent)
                    percent = width.value;
            }
            float const min = inner.min + edges;
            float const max = std::max(inner.max + edges, min);
            if (cell.column_span <= 1) {
                table::ColumnInput& column = setup.input.columns[static_cast<std::size_t>(cell.column)];
                column.min = std::max(column.min, min);
                column.max = std::max(column.max, max);
                if (fixed)
                    column.fixed = std::max(column.fixed.value_or(0.0f), *fixed);
                if (percent)
                    column.percent = std::max(column.percent.value_or(0.0f), *percent);
            } else {
                setup.input.spans.push_back({ cell.column, cell.column_span, min, max, fixed, percent });
            }
        }
        for (std::size_t c = 0; c < n; ++c) {
            table::Column const& column = structure.columns[c];
            if (!column.style)
                continue;
            LengthPercent const& width = column.style->width;
            if (width.kind == LengthPercent::Kind::Px)
                setup.input.columns[c].fixed = std::max(setup.input.columns[c].fixed.value_or(0.0f), width.value);
            else if (width.kind == LengthPercent::Kind::Percent)
                setup.input.columns[c].percent
                    = std::max(setup.input.columns[c].percent.value_or(0.0f), width.value);
        }
        setup.input.fixed_layout = style.table_layout == css::TableLayout::Fixed;
        return setup;
    }

    // A table's intrinsic widths: its border box at its narrowest and at
    // its widest — or as written, when its width is a length.
    Intrinsic table_intrinsic_widths(std::vector<dom::Node const*> const& children, ComputedStyle const& style,
        dom::Element const* owner) const
    {
        TableSetup setup = table_setup(children, style, owner, 0);
        if (style.width.kind == LengthPercent::Kind::Px) {
            bool const border_box = owner && owner->is_html("table") && is_table_display(style.display);
            setup.input.width = style.width.value + (border_box ? 0.0f : setup.input.edges);
        }
        table::WidthResult const widths = table::compute_widths(setup.input);
        if (setup.input.width)
            return { widths.width, widths.width };
        return { widths.min, widths.max };
    }

    // The table (CSS 2.1 §17): the wrapper box holds the captions and the
    // table box; the table box holds the row groups, rows and cells, with
    // the column and row backgrounds under the cells. `element` is the
    // table element (null for an anonymous table around `children`);
    // `owner` is the element the boxes answer to.
    Box layout_table(dom::Element const* element, dom::Element const* owner,
        std::vector<dom::Node const*> const& children, ComputedStyle const& style, float x, float y,
        float containing_width, int list_depth, FloatContext& floats, BlockOptions const& options) const
    {
        (void)floats;
        using css::VerticalAlign;
        TableSetup setup = table_setup(children, style, owner, containing_width);
        if (setup.collapse)
            rewrite_collapsed_styles(setup, style);
        table::Structure const& structure = setup.structure;
        int const n = structure.column_count;
        auto const m = static_cast<int>(structure.rows.size());
        auto const at = [](int i) { return static_cast<std::size_t>(i); };
        float const hs = setup.spacing_h;
        float const vs = setup.spacing_v;

        // The width: settled by a formatting context, written, else
        // shrink-to-fit in the room the margins leave.
        float const margin_left = resolve(style.margin_left, containing_width);
        float const margin_right = resolve(style.margin_right, containing_width);
        // An HTML table's width and height are its border box; another
        // element's with display: table are its content box — unless it
        // writes box-sizing: border-box, which says the same thing.
        bool const border_box = (element && element->is_html("table")) || sizes_border_box(style);
        if (options.content_width)
            setup.input.width = *options.content_width + setup.input.edges;
        else if (!style.width.is_auto())
            // The width and its bounds name the same box here, so nothing
            // comes off the bounds: zero edges, whichever box that is.
            setup.input.width = clamp_width(style, resolve(style.width, containing_width), containing_width, 0.0f)
                + (border_box ? 0.0f : setup.input.edges);
        setup.input.available = std::max(0.0f, containing_width - margin_left - margin_right);
        table::WidthResult const widths = table::compute_widths(setup.input);
        float const table_width = widths.width;
        // The wrapper is as wide as the table box, and never narrower than
        // the narrowest a caption can be (CSS 2.2 §17.5.2's CAPMIN).
        float caption_width = table_width;
        for (table::Caption const& caption : structure.captions) {
            float const edges = resolve(caption.style->margin_left, table_width) + resolve(caption.style->margin_right, table_width);
            caption_width = std::max(caption_width, intrinsic_widths(*caption.element, *caption.style).min + edges);
        }

        // Auto margins center the table, whatever its width.
        float wrapper_x = x + margin_left;
        if (!options.zero_auto_margins && !options.content_width) {
            bool const auto_left = style.margin_left.is_auto();
            bool const auto_right = style.margin_right.is_auto();
            float const free = containing_width - table_width - margin_left - margin_right;
            if (auto_left && auto_right)
                wrapper_x = x + std::max(0.0f, free / 2);
            else if (auto_left)
                wrapper_x = x + std::max(0.0f, free);
            else if (std::optional<BlockPlace> const placed_by_self = block_place(style, options); !auto_right && placed_by_self)
                wrapper_x = x + margin_left + block_place_offset(*placed_by_self, free, options.containing_rtl);
            else if (!auto_right && options.containing_block_align != 0)
                wrapper_x = x + margin_left
                    + (options.containing_block_align == 2 ? std::max(0.0f, free) / 2.0f
                            : options.containing_block_align == 3 ? std::max(0.0f, free)
                                                                  : 0.0f);
            else if (!auto_right && options.containing_rtl)
                wrapper_x = x + margin_left + free; // §10.3.3: the left margin gives way
        }

        Box wrapper;
        wrapper.element = owner;
        wrapper.x = wrapper_x;
        wrapper.y = y;
        wrapper.width = caption_width;
        float cursor = y;
        // A ::before or ::after of the table out of the flow is placed
        // against its containing block as any such box is, from the table's
        // corner (an in-flow one would be wrapped in an anonymous cell, not
        // built yet).
        if (element) {
            for (css::GeneratedBox const* const box : { before_of(&style), after_of(&style) }) {
                if (box && box->style.out_of_flow()) {
                    bool const rtl = style.direction == css::Direction::Rtl;
                    record_out_of_flow(*element, box->style, std::make_pair(rtl ? wrapper_x + table_width : wrapper_x, y), rtl);
                }
            }
        }
        auto const lay_caption = [&](table::Caption const& caption) {
            FloatContext scratch;
            float const top = resolve(caption.style->margin_top, caption_width);
            float const bottom = resolve(caption.style->margin_bottom, caption_width);
            Box box = layout_block(*caption.element, *caption.style, wrapper_x, cursor + top, caption_width,
                list_depth, scratch, BlockOptions {});
            cursor = box.y + box.height + bottom;
            mark_positioned(box, *caption.style, caption_width, style.direction == css::Direction::Rtl);
            wrapper.children.push_back(std::move(box));
        };
        for (table::Caption const& caption : structure.captions) {
            if (caption.style->caption_side == css::CaptionSide::Top)
                lay_caption(caption);
        }

        Box box;
        box.element = element ? element : owner;
        box.style = setup.box_style ? setup.box_style : &style;
        box.x = wrapper_x;
        box.y = cursor;
        box.width = table_width;
        float const grid_x = wrapper_x + setup.edges_left;
        float const grid_y = cursor + setup.edges_top;
        std::vector<float> column_x(at(n) + 1, grid_x + hs);
        {
            float cx = grid_x + hs;
            for (int c = 0; c < n; ++c) {
                column_x[at(c)] = cx;
                cx += widths.columns[at(c)] + hs;
            }
            column_x[at(n)] = cx; // past the last gutter
        }
        // Column one of a right-to-left table is the rightmost (CSS 2.1
        // §17.2). The widths, the spacing and the spans are settled above
        // in column order; the run is mirrored here, so a box's distance
        // from the left of the columns becomes the same distance from
        // their right. It is the TABLE's own direction that orders them,
        // not the direction of whatever contains it.
        bool const columns_rtl = style.direction == css::Direction::Rtl;
        float const columns_left = grid_x + hs;
        float const columns_right = n > 0 ? column_x[at(n)] - hs : columns_left;
        auto const across = [&](float left, float width) {
            return columns_rtl ? columns_left + columns_right - left - width : left;
        };

        // The cells, laid out at the origin at their widths.
        enum class CellAlign : std::uint8_t { Baseline, Top, Middle, Bottom };
        struct CellBox {
            Box fragment;
            float height = 0; // as laid out
            float min_height = 0; // a written height
            float baseline = 0; // the first baseline's distance from the top
            float width = 0;
            CellAlign align = CellAlign::Baseline;
        };
        std::vector<CellBox> boxes(structure.cells.size());
        for (std::size_t i = 0; i < structure.cells.size(); ++i) {
            table::Cell const& cell = structure.cells[i];
            CellBox& out = boxes[i];
            float width = hs * static_cast<float>(cell.column_span - 1);
            for (int c = cell.column; c < cell.column + cell.column_span && c < n; ++c)
                width += widths.columns[at(c)];
            out.width = width;
            float const cell_x
                = n > 0 ? across(column_x[at(std::min(cell.column, n - 1))], width) : grid_x;
            FloatContext scratch;
            if (cell.anonymous()) {
                Box anon;
                table::Row const& row = structure.rows[at(cell.row)];
                dom::Element const* const holder = row.element ? row.element : owner;
                anon.element = holder;
                anon.x = cell_x;
                anon.width = width;
                if (holder) {
                    float const height = layout_children(*holder, *cell.style, cell_x, 0, width, anon, list_depth,
                        scratch, false, false, std::nullopt, &cell.nodes, true);
                    anon.height = std::max(height, scratch.lowest_bottom().value_or(0.0f));
                }
                // Its baseline is its first in-flow child's, as a cell
                // with an element has it from its block.
                for (Box const& child : anon.children) {
                    if (anon.first_baseline)
                        break;
                    if (!child.floating && !child.out_of_flow && child.first_baseline)
                        anon.first_baseline = child.first_baseline;
                }
                out.fragment = std::move(anon);
            } else {
                ComputedStyle const& s = *cell.style;
                float const edges = cell_horizontal_edges(s, width);
                BlockOptions cell_options;
                cell_options.content_width = std::max(0.0f, width - edges);
                cell_options.own_context = true;
                cell_options.zero_auto_margins = true;
                cell_options.height_is_minimum = true;
                // A cell has no margins: its box starts at its column.
                out.fragment = layout_block(*cell.element, s, cell_x - resolve(s.margin_left, width), 0, width,
                    list_depth, scratch, cell_options);
                // §17.5.3: a written height (and minimum) raises the row, and
                // the content is aligned in what the row settles on.
                float const cell_edges = cell_vertical_edges(s, width);
                if (s.height.kind == LengthPercent::Kind::Px)
                    out.min_height = s.height.value + cell_edges;
                if (s.min_height.kind == LengthPercent::Kind::Px)
                    out.min_height = std::max(out.min_height, s.min_height.value + cell_edges);
            }
            out.height = out.fragment.height;
            // A cell's vertical-align (CSS 2.1 §17.5.3; css-inline-3 §4.2):
            // the line-relative shifts top and bottom, and middle.
            VerticalAlign const& cell_align = cell.style->vertical_align;
            out.align = cell_align.shift == VerticalAlign::Shift::Top ? CellAlign::Top
                : cell_align.shift == VerticalAlign::Shift::Bottom    ? CellAlign::Bottom
                : cell_align.shift == VerticalAlign::Shift::Center || cell_align.alignment == css::BaselineMetric::Middle
                    ? CellAlign::Middle
                    : CellAlign::Baseline;
            // align-content, when it is not normal, says it instead
            // (css-align-3 §5.1.1).
            if (css::AlignmentWord const& content = cell.style->align_content_word;
                content.keyword != css::AlignmentKeyword::Normal && !cell.anonymous()) {
                using K = css::AlignmentKeyword;
                out.align = content.keyword == K::Baseline ? (content.last ? CellAlign::Bottom : CellAlign::Baseline)
                    : content.keyword == K::End || content.keyword == K::FlexEnd ? CellAlign::Bottom
                    : content.keyword == K::Center || content.keyword == K::SpaceAround || content.keyword == K::SpaceEvenly
                        ? CellAlign::Middle
                        : CellAlign::Top;
            }
            // The cell's baseline: its first line's, else the bottom of its content.
            if (out.fragment.first_baseline) {
                out.baseline = *out.fragment.first_baseline - out.fragment.y;
            } else {
                float const bottom_edges = cell.anonymous()
                    ? 0.0f
                    : resolve(cell.style->padding_bottom, width) + cell.style->border_bottom.width;
                out.baseline = std::max(0.0f, out.height - bottom_edges);
            }
        }

        // Row heights: the tallest cell of one row, the baseline-aligned
        // ones lined up first; a spanning cell that needs more gets it from
        // the last row it spans; a written row height is a floor.
        std::vector<float> row_height(at(m), 0.0f);
        std::vector<float> row_baseline(at(m), 0.0f);
        for (int r = 0; r < m; ++r) {
            table::Row const& row = structure.rows[at(r)];
            if (row.element && row.style && row.style->height.kind == LengthPercent::Kind::Px)
                row_height[at(r)] = row.style->height.value;
        }
        for (std::size_t i = 0; i < structure.cells.size(); ++i) {
            table::Cell const& cell = structure.cells[i];
            if (cell.row_span == 1 && boxes[i].align == CellAlign::Baseline)
                row_baseline[at(cell.row)] = std::max(row_baseline[at(cell.row)], boxes[i].baseline);
        }
        for (std::size_t i = 0; i < structure.cells.size(); ++i) {
            table::Cell const& cell = structure.cells[i];
            if (cell.row_span != 1)
                continue;
            float needed = std::max(boxes[i].height, boxes[i].min_height);
            if (boxes[i].align == CellAlign::Baseline)
                needed = std::max(needed, boxes[i].height + (row_baseline[at(cell.row)] - boxes[i].baseline));
            row_height[at(cell.row)] = std::max(row_height[at(cell.row)], needed);
        }
        for (std::size_t i = 0; i < structure.cells.size(); ++i) {
            table::Cell const& cell = structure.cells[i];
            if (cell.row_span <= 1)
                continue;
            int const last = std::min(cell.row + cell.row_span, m) - 1;
            float spanned = vs * static_cast<float>(last - cell.row);
            for (int r = cell.row; r <= last; ++r)
                spanned += row_height[at(r)];
            float const needed = std::max(boxes[i].height, boxes[i].min_height);
            if (needed > spanned)
                row_height[at(last)] += needed - spanned;
        }
        // A written height on the table stretches the rows, in proportion;
        // a table with no rows is that tall regardless.
        float rows_total = m > 0 ? vs * static_cast<float>(m + 1) : 0.0f;
        for (float const height : row_height)
            rows_total += height;
        {
            std::optional<float> target;
            float const vertical_edges = setup.edges_top + setup.edges_bottom;
            if (options.content_height)
                target = *options.content_height;
            else if (style.height.kind == LengthPercent::Kind::Px)
                target = style.height.value - (border_box ? vertical_edges : 0.0f);
            else if (style.height.kind == LengthPercent::Kind::Percent && options.containing_height)
                target = resolve(style.height, *options.containing_height) - (border_box ? vertical_edges : 0.0f);
            if (target && *target > rows_total) {
                float const extra = *target - rows_total;
                float sum = 0;
                for (float const height : row_height)
                    sum += height;
                for (float& height : row_height)
                    height += sum > 0 ? extra * height / sum : extra / static_cast<float>(std::max(m, 1));
                rows_total = *target;
            }
        }
        std::vector<float> row_y(at(m) + 1, grid_y);
        {
            float cy = grid_y + (m > 0 ? vs : 0.0f);
            for (int r = 0; r < m; ++r) {
                row_y[at(r)] = cy;
                cy += row_height[at(r)] + vs;
            }
            row_y[at(m)] = cy;
        }
        float const grid_bottom = m > 0 ? row_y[at(m)] : grid_y + rows_total;
        box.height = grid_bottom - grid_y + setup.edges_top + setup.edges_bottom;
        float const rows_top = m > 0 ? row_y[0] : grid_y;
        float const rows_bottom = m > 0 ? grid_bottom - vs : grid_y;

        // Column groups and columns: backgrounds under the rows.
        auto const background_of = [](ComputedStyle const* s) -> std::optional<Color> {
            if (!s || s->background_color.a == 0)
                return std::nullopt;
            return s->background_color;
        };
        auto const pictured = [](ComputedStyle const* s) -> ComputedStyle const* {
            return s && s->background_images && !s->background_images->empty() ? s : nullptr;
        };
        for (table::ColumnGroup const& group : structure.column_groups) {
            std::optional<Color> const background = background_of(group.style);
            if ((!background && !pictured(group.style)) || group.count <= 0 || group.first >= n)
                continue;
            Box f;
            f.element = group.element;
            f.background = background;
            f.background_style = pictured(group.style);
            int const last = std::min(group.first + group.count, n);
            f.width = column_x[at(last)] - hs - column_x[at(group.first)];
            f.x = across(column_x[at(group.first)], f.width);
            f.y = rows_top;
            f.height = std::max(0.0f, rows_bottom - rows_top);
            box.children.push_back(std::move(f));
        }
        for (int c = 0; c < n; ++c) {
            table::Column const& column = structure.columns[at(c)];
            std::optional<Color> const background = background_of(column.style);
            if (!background && !pictured(column.style))
                continue;
            Box f;
            f.element = column.element;
            f.background = background;
            f.background_style = pictured(column.style);
            f.width = widths.columns[at(c)];
            f.x = across(column_x[at(c)], f.width);
            f.y = rows_top;
            f.height = std::max(0.0f, rows_bottom - rows_top);
            box.children.push_back(std::move(f));
        }

        // Row groups, rows, and the cells in them, each cell's content
        // placed in its box by vertical-align.
        std::optional<float> table_baseline;
        for (table::RowGroup const& group : structure.groups) {
            Box gf;
            gf.element = group.element;
            gf.background = group.element ? background_of(group.style) : std::nullopt;
            gf.background_style = group.element ? pictured(group.style) : nullptr;
            gf.x = n > 0 ? column_x[0] : grid_x;
            gf.width = n > 0 ? column_x[at(n)] - hs - gf.x : 0.0f;
            if (!group.rows.empty()) {
                std::size_t const first = group.rows.front();
                std::size_t const last = group.rows.back();
                gf.y = row_y[first];
                gf.height = row_y[last] + row_height[last] - gf.y;
            } else {
                gf.y = grid_y;
            }
            for (std::size_t const r : group.rows) {
                table::Row const& row = structure.rows[r];
                Box rf;
                rf.element = row.element;
                rf.background = row.element ? background_of(row.style) : std::nullopt;
                rf.background_style = row.element ? pictured(row.style) : nullptr;
                rf.x = gf.x;
                rf.width = gf.width;
                rf.y = row_y[r];
                rf.height = row_height[r];
                for (std::size_t const ci : row.cells) {
                    table::Cell const& cell = structure.cells[ci];
                    CellBox& cb = boxes[ci];
                    int const last = std::min(cell.row + cell.row_span, m) - 1;
                    float cell_height = vs * static_cast<float>(last - cell.row);
                    for (int rr = cell.row; rr <= last; ++rr)
                        cell_height += row_height[at(rr)];
                    float shift = 0;
                    switch (cb.align) {
                    case CellAlign::Middle:
                        shift = (cell_height - cb.height) / 2;
                        break;
                    case CellAlign::Bottom:
                        shift = cell_height - cb.height;
                        break;
                    case CellAlign::Baseline:
                        shift = row_baseline[at(cell.row)] - cb.baseline;
                        break;
                    default:
                        break;
                    }
                    shift = std::max(0.0f, shift);
                    shift_fragment(cb.fragment, 0, row_y[at(cell.row)] + shift);
                    cb.fragment.y = row_y[at(cell.row)];
                    cb.fragment.height = cell_height;
                    if (!cell.anonymous())
                        mark_positioned(cb.fragment, *cell.style, cb.width, style.direction == css::Direction::Rtl);
                    if (!table_baseline && cell.row == 0 && cb.fragment.first_baseline)
                        table_baseline = cb.fragment.first_baseline;
                    rf.children.push_back(std::move(cb.fragment));
                }
                gf.children.push_back(std::move(rf));
            }
            box.children.push_back(std::move(gf));
        }
        // The table's baseline is its first row's.
        box.first_baseline = table_baseline;
        box.last_baseline = table_baseline;
        cursor = box.y + box.height;
        wrapper.children.push_back(std::move(box));
        for (table::Caption const& caption : structure.captions) {
            if (caption.style->caption_side == css::CaptionSide::Bottom)
                lay_caption(caption);
        }
        wrapper.height = cursor - y;
        wrapper.first_baseline = table_baseline;
        wrapper.last_baseline = table_baseline;
        return wrapper;
    }

    // --- Grid ---------------------------------------------------------------------

    // A grid item: an element child, the container's own text wrapped in
    // an anonymous block, or one of its generated boxes (element = the
    // container, style = the box's own).
    struct GridItem {
        dom::Element const* element = nullptr;
        ComputedStyle const* style = nullptr;
        std::vector<InlineItem> inline_items;
        css::GeneratedBox const* generated = nullptr;
        int order = 0;
        grid::Area area;
        // Settled by the column pass: the content width, and where the
        // margin box starts across its area; then the content height at
        // that width, for the row pass.
        float content_width = 0;
        float x_offset = 0;
        float measured_height = 0;
        // Whether justify-self stretched a picture (or another box that keeps
        // its own size under normal alignment) across its area.
        bool stretched_width = false;
        // How far this item is pushed down its area so that its first
        // baseline meets the one its row shares.
        float baseline_shift = 0;
    };

    // css-grid-2 §9: a subgrid's tracks in an axis it subgrids, as its
    // parent gives them: each one's start and end from the subgrid's
    // content edge.
    using LineNames = std::vector<std::vector<std::string>>;

    struct SubgridAxis {
        std::vector<float> starts;
        std::vector<float> ends;
        LineNames names; // the parent's names of the lines it spans (§9.6)
    };

    // The names a parent's lines carry over a subgrid's span, one entry per
    // line of the subgrid; `offset` is where the parent's explicit grid
    // starts in its implicit one.
    static LineNames inherited_names(grid::AxisLines const& lines, int offset, int first, int count)
    {
        LineNames names(static_cast<std::size_t>(std::max(0, count)) + 1);
        for (int k = 0; k <= count; ++k) {
            int const line = first + k - offset;
            if (line >= 0 && line < static_cast<int>(lines.names.size()))
                names[static_cast<std::size_t>(k)] = lines.names[static_cast<std::size_t>(line)];
        }
        return names;
    }

    struct SubgridFrame {
        std::optional<SubgridAxis> columns;
        std::optional<SubgridAxis> rows;
    };

    // Whether a grid item subgrids its columns (or rows): it is a grid
    // container itself and its template there says subgrid.
    static bool subgrids(ComputedStyle const& item, bool columns)
    {
        if (!is_grid_container(item) || item.grid_lanes)
            return false;
        css::GridTrackList const* const list = (columns ? item.grid_template_columns : item.grid_template_rows).get();
        return list && list->subgrid;
    }

    // Pulls each item's area into a subgridded axis's tracks: a subgrid
    // has no implicit tracks there (§9.2), so a line past its edge is its
    // edge.
    static void clamp_to_subgrid(std::vector<GridItem>& items, grid::PlacedGrid& placed, std::optional<int> columns,
        std::optional<int> rows)
    {
        for (GridItem& item : items) {
            if (columns) {
                int const n = std::max(1, *columns);
                int const start = std::clamp(item.area.column_start - placed.column_offset, 0, n - 1);
                int const span = std::max(1, item.area.column_end - item.area.column_start);
                item.area.column_start = start;
                item.area.column_end = std::min(n, start + span);
            }
            if (rows) {
                int const n = std::max(1, *rows);
                int const start = std::clamp(item.area.row_start - placed.row_offset, 0, n - 1);
                int const span = std::max(1, item.area.row_end - item.area.row_start);
                item.area.row_start = start;
                item.area.row_end = std::min(n, start + span);
            }
        }
        if (columns) {
            placed.columns = std::max(1, *columns);
            placed.column_offset = 0;
        }
        if (rows) {
            placed.rows = std::max(1, *rows);
            placed.row_offset = 0;
        }
    }

    // The items in order-modified document order. Out-of-flow children are
    // recorded against the container — but only by a caller that is laying
    // the grid out. One that is merely measuring its intrinsic widths has no
    // content box to record against and answers no width here.
    std::vector<GridItem> collect_grid_items(dom::Element const& container, ComputedStyle const& style,
        float content_x, float content_y, std::optional<float> content_width) const
    {
        std::vector<GridItem> items;
        std::vector<InlineItem> pending;
        auto const flush_text = [&] {
            bool content = false;
            for (InlineItem const& item : pending)
                content = content || is_inline_content(item);
            if (content) {
                GridItem item;
                item.style = &style;
                item.inline_items = std::move(pending);
                items.push_back(std::move(item));
            }
            pending.clear();
        };
        auto const add_generated = [&](css::GeneratedBox const& box, dom::Element const& owner) {
            if (is_contents(box.style)) {
                // No item of its own: its text joins the text around it.
                append_generated(box, owner, pending);
                return;
            }
            if (box.style.out_of_flow()) {
                // Out of the flow, as an element child is: no item, placed
                // against the container once it is done (and, as there, not
                // recorded by a pass that only measures).
                flush_text();
                if (content_width) {
                    bool const static_rtl = style.direction == css::Direction::Rtl;
                    record_out_of_flow(owner, box.style,
                        std::make_pair(static_rtl ? content_x + *content_width : content_x, content_y), static_rtl);
                }
                return;
            }
            flush_text();
            GridItem item;
            item.element = &owner;
            item.style = &box.style;
            item.generated = &box;
            item.order = box.style.order;
            std::u32string const text = decode_utf8(box.text);
            if (!text.empty())
                append_text(text, &box.style, item.inline_items, &owner);
            items.push_back(std::move(item));
        };
        // The container's children, and a display: contents child's
        // generated boxes and children where it stands (CSS Display 3 §2.5).
        std::function<void(dom::Element const&, ComputedStyle const&)> children_of;
        children_of = [&](dom::Element const& parent, ComputedStyle const& parent_style) {
        if (css::GeneratedBox const* const before = before_of(&parent_style))
            add_generated(*before, parent);
        for (dom::Node const* child : dom::flat_children(parent)) {
            if (hidden_by_details(*child))
                continue;
            if (child->is_text()) {
                std::u32string const text = decode_utf8(static_cast<dom::Text const*>(child)->data);
                if (!text.empty())
                    append_text(text, &parent_style, pending, &parent);
                continue;
            }
            if (!child->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*child);
            ComputedStyle const* child_style = style_of(element);
            if (!child_style || child_style->display == Display::None)
                continue;
            if (is_contents(*child_style)) {
                children_of(element, *child_style);
                continue;
            }
            if (child_style->out_of_flow()) {
                // Not an item, but it parts the text on either side of it
                // into two anonymous items, as in a flex container.
                flush_text();
                // Measuring a container's intrinsic widths is not laying it
                // out. The measurement runs under whatever absolute_stack
                // frame the ancestor asking for the width is in, which is a
                // different list from the one the real pass records into,
                // and record_out_of_flow dedupes within one list only — so a
                // record made here is never replaced by the real one. It is a
                // second registration, and the box is placed twice.
                if (content_width) {
                    bool const static_rtl = style.direction == css::Direction::Rtl;
                    record_out_of_flow(element, *child_style,
                        std::make_pair(static_rtl ? content_x + *content_width : content_x, content_y),
                        static_rtl);
                }
                continue;
            }
            flush_text();
            GridItem item;
            item.element = &element;
            item.style = child_style;
            item.order = child_style->order;
            items.push_back(std::move(item));
        }
        if (css::GeneratedBox const* const after = after_of(&parent_style))
            add_generated(*after, parent);
        };
        children_of(container, style);
        flush_text();
        std::stable_sort(items.begin(), items.end(),
            [](GridItem const& a, GridItem const& b) { return a.order < b.order; });
        return items;
    }

    // A track sizing function's side with its length resolved: a percentage
    // is of the container's content size in that axis, auto while that is
    // indefinite.
    static grid::Breadth breadth_of(css::TrackBreadth const& breadth, std::optional<float> percent_base)
    {
        grid::Breadth out;
        switch (breadth.kind) {
        case css::TrackBreadth::Kind::Length:
            if (breadth.length.kind == LengthPercent::Kind::Px) {
                out.kind = grid::Breadth::Kind::Fixed;
                out.value = breadth.length.value;
            } else if (percent_base) {
                out.kind = grid::Breadth::Kind::Fixed;
                out.value = resolve(breadth.length, *percent_base);
            } else {
                out.kind = grid::Breadth::Kind::Auto;
            }
            break;
        case css::TrackBreadth::Kind::Flex:
            out.kind = grid::Breadth::Kind::Flex;
            out.value = breadth.fr;
            break;
        case css::TrackBreadth::Kind::Auto:
            out.kind = grid::Breadth::Kind::Auto;
            break;
        case css::TrackBreadth::Kind::MinContent:
            out.kind = grid::Breadth::Kind::MinContent;
            break;
        case css::TrackBreadth::Kind::MaxContent:
            out.kind = grid::Breadth::Kind::MaxContent;
            break;
        }
        return out;
    }

    static grid::Track track_of(css::TrackSize const& size, std::optional<float> percent_base)
    {
        grid::Track track;
        track.min = breadth_of(size.min, percent_base);
        track.max = breadth_of(size.max, percent_base);
        if (track.min.kind == grid::Breadth::Kind::Flex)
            track.min.kind = grid::Breadth::Kind::Auto;
        if (size.fit_content) {
            if (size.fit_content->kind == LengthPercent::Kind::Px)
                track.fit_content = size.fit_content->value;
            else if (percent_base)
                track.fit_content = resolve(*size.fit_content, *percent_base);
        }
        return track;
    }

    // The explicit tracks of one axis: the template's list with its
    // auto-repeat expanded to what fits, padded to the areas' extent, and
    // the line names — the template's own and the areas' -start and -end.
    struct AxisTracks {
        std::vector<grid::Track> tracks;
        grid::AxisLines lines;
        // The auto-repeat's tracks, for auto-fit's collapsing of empty ones.
        std::size_t repeat_first = 0;
        std::size_t repeat_count = 0;
        bool fit = false;
    };

    // A subgrid's explicit grid in an axis it subgrids: as many auto tracks
    // as it spans, its lines named by its line-name list (an auto-fill
    // repetition filling what the listed names leave).
    static AxisTracks subgrid_axis(css::GridTrackList const* list, int count, LineNames const* inherited = nullptr)
    {
        AxisTracks axis;
        axis.tracks.assign(static_cast<std::size_t>(std::max(0, count)), grid::Track {});
        axis.lines.names.assign(static_cast<std::size_t>(std::max(0, count)) + 1, {});
        if (inherited) {
            for (std::size_t i = 0; i < inherited->size() && i < axis.lines.names.size(); ++i)
                axis.lines.names[i] = (*inherited)[i];
        }
        if (!list)
            return axis;
        std::vector<std::vector<std::string>> names = list->subgrid_names;
        if (!list->subgrid_fill_names.empty()) {
            std::size_t const lines = axis.lines.names.size();
            std::size_t const room = lines > names.size() ? lines - names.size() : 0;
            std::size_t const per = list->subgrid_fill_names.size();
            std::vector<std::vector<std::string>> filled;
            for (std::size_t r = 0; r + per <= room; r += per)
                filled.insert(filled.end(), list->subgrid_fill_names.begin(), list->subgrid_fill_names.end());
            std::size_t const at = std::min(list->subgrid_fill_at, names.size());
            names.insert(names.begin() + static_cast<std::ptrdiff_t>(at), filled.begin(), filled.end());
        }
        for (std::size_t i = 0; i < names.size() && i < axis.lines.names.size(); ++i)
            axis.lines.names[i].insert(axis.lines.names[i].begin(), names[i].begin(), names[i].end());
        return axis;
    }


    // `available` is the container's definite content size in this axis;
    // while it is indefinite an auto-repeat is counted against the maximum
    // size, else the minimum size, else it repeats once.
    // `repeat_sizes`, when given, are the sizes an intrinsic auto-repeat's
    // tracks count with (one per track of the repetition), and `forced`
    // a number of repetitions to make whatever fits.
    static AxisTracks explicit_tracks(css::GridTrackList const* list, css::GridAreas const* areas, bool columns,
        std::optional<float> available, std::optional<float> max_size, std::optional<float> min_size, float gap,
        std::vector<css::TrackSize> const* auto_sizes, std::vector<float> const* repeat_sizes = nullptr,
        std::optional<int> forced = std::nullopt)
    {
        AxisTracks axis;
        std::vector<std::vector<std::string>> line_names;
        std::vector<std::string> carried; // names for the next line
        auto const append = [&](css::GridTrackList::Track const& track) {
            std::vector<std::string> names = carried;
            names.insert(names.end(), track.names.begin(), track.names.end());
            carried.clear();
            line_names.push_back(std::move(names));
            axis.tracks.push_back(track_of(track.size, available));
        };
        auto const expand_repeat = [&] {
            int repetitions = 1;
            {
                auto const size_for_count = [&](css::TrackSize const& size) {
                    // Its max when definite, floored by a definite min; else
                    // its min (css-grid-2 §7.2.3.2).
                    grid::Track const track = track_of(size, available);
                    bool const min_fixed = track.min.kind == grid::Breadth::Kind::Fixed;
                    if (track.max.kind == grid::Breadth::Kind::Fixed)
                        return min_fixed ? std::max(track.max.value, track.min.value) : track.max.value;
                    if (min_fixed)
                        return track.min.value;
                    return 0.0f;
                };
                float fixed = 0;
                for (css::GridTrackList::Track const& track : list->tracks)
                    fixed += size_for_count(track.size);
                float repeat = 0;
                for (std::size_t k = 0; k < list->auto_repeat_tracks.size(); ++k) {
                    bool const hypothetical = repeat_sizes && k < repeat_sizes->size();
                    repeat += hypothetical ? (*repeat_sizes)[k] : size_for_count(list->auto_repeat_tracks[k].size);
                }
                auto const fixed_count = static_cast<int>(list->tracks.size());
                auto const repeat_count = static_cast<int>(list->auto_repeat_tracks.size());
                if (available)
                    repetitions = grid::repetitions_that_fit(*available, false, fixed, fixed_count, repeat,
                        repeat_count, gap);
                else if (max_size)
                    repetitions = grid::repetitions_that_fit(*max_size, false, fixed, fixed_count, repeat,
                        repeat_count, gap);
                else if (min_size)
                    repetitions = grid::repetitions_that_fit(*min_size, true, fixed, fixed_count, repeat,
                        repeat_count, gap);
                if (forced)
                    repetitions = *forced;
            }
            axis.repeat_first = axis.tracks.size();
            axis.fit = list->auto_repeat == css::GridTrackList::AutoRepeat::Fit;
            carried.insert(carried.end(), list->auto_repeat_leading_names.begin(),
                list->auto_repeat_leading_names.end());
            for (int r = 0; r < repetitions; ++r) {
                for (css::GridTrackList::Track const& track : list->auto_repeat_tracks)
                    append(track);
                carried = list->auto_repeat_trailing_names;
            }
            axis.repeat_count = axis.tracks.size() - axis.repeat_first;
            // The names after the last repetition are already on the next
            // track (or the list's end) — the parser put them there.
            carried.clear();
        };
        if (list) {
            bool const repeats = list->auto_repeat != css::GridTrackList::AutoRepeat::None;
            for (std::size_t i = 0; i < list->tracks.size(); ++i) {
                if (repeats && i == list->auto_repeat_at)
                    expand_repeat();
                append(list->tracks[i]);
            }
            if (repeats && list->auto_repeat_at >= list->tracks.size())
                expand_repeat();
            carried.insert(carried.end(), list->trailing_names.begin(), list->trailing_names.end());
        }
        // The areas may reach past the template; the tracks added take
        // their sizes from grid-auto-columns or -rows, from its start.
        int const from_areas = areas ? (columns ? areas->columns : areas->rows) : 0;
        for (int k = 0; static_cast<int>(axis.tracks.size()) < from_areas; ++k) {
            css::GridTrackList::Track track;
            if (auto_sizes && !auto_sizes->empty())
                track.size = (*auto_sizes)[static_cast<std::size_t>(k) % auto_sizes->size()];
            append(track);
        }
        line_names.push_back(std::move(carried));
        if (areas) {
            for (css::GridAreas::Area const& area : areas->areas) {
                auto const start = static_cast<std::size_t>((columns ? area.column_start : area.row_start) - 1);
                auto const end = static_cast<std::size_t>((columns ? area.column_end : area.row_end) - 1);
                if (start < line_names.size())
                    line_names[start].push_back(area.name + "-start");
                if (end < line_names.size())
                    line_names[end].push_back(area.name + "-end");
            }
        }
        axis.lines.names = std::move(line_names);
        return axis;
    }

    // The implicit grid's tracks in one axis: the explicit ones with the
    // implicit ones before and after them, sized by grid-auto-columns or
    // -rows — the pattern runs forwards after the explicit grid and
    // backwards before it.
    static std::vector<grid::Track> implicit_tracks(AxisTracks const& axis, int count, int offset,
        std::vector<css::TrackSize> const* auto_sizes, std::optional<float> percent_base)
    {
        std::vector<grid::Track> tracks;
        auto const explicit_count = static_cast<int>(axis.tracks.size());
        auto const pattern = [&](int k) {
            if (!auto_sizes || auto_sizes->empty())
                return grid::Track {};
            auto const n = static_cast<int>(auto_sizes->size());
            int const i = ((k % n) + n) % n;
            return track_of((*auto_sizes)[static_cast<std::size_t>(i)], percent_base);
        };
        for (int i = 0; i < count; ++i) {
            if (i < offset)
                tracks.push_back(pattern(i - offset)); // -1 is the one just before the grid
            else if (i - offset < explicit_count)
                tracks.push_back(axis.tracks[static_cast<std::size_t>(i - offset)]);
            else
                tracks.push_back(pattern(i - offset - explicit_count));
        }
        return tracks;
    }

    // auto-fit: a repetition's track that no item spans collapses.
    static void collapse_empty(std::vector<grid::Track>& tracks, AxisTracks const& axis, int offset,
        std::vector<GridItem> const& items, bool columns)
    {
        if (!axis.fit || axis.repeat_count == 0)
            return;
        for (std::size_t k = 0; k < axis.repeat_count; ++k) {
            int const t = offset + static_cast<int>(axis.repeat_first + k);
            if (t < 0 || t >= static_cast<int>(tracks.size()))
                continue;
            bool used = false;
            for (GridItem const& item : items) {
                int const start = columns ? item.area.column_start : item.area.row_start;
                int const end = columns ? item.area.column_end : item.area.row_end;
                if (start <= t && t < end) {
                    used = true;
                    break;
                }
            }
            if (!used)
                tracks[static_cast<std::size_t>(t)].collapsed = true;
        }
    }

    // The tracks' free space goes where the content-distribution says.
    static grid::Distribution distribution_of(css::JustifyContent justify)
    {
        using css::JustifyContent;
        switch (justify) {
        case JustifyContent::Normal:
        case JustifyContent::Stretch: return grid::Distribution::Stretch;
        case JustifyContent::FlexStart: return grid::Distribution::Start;
        case JustifyContent::FlexEnd: return grid::Distribution::End;
        case JustifyContent::Center: return grid::Distribution::Center;
        case JustifyContent::SpaceBetween: return grid::Distribution::SpaceBetween;
        case JustifyContent::SpaceAround: return grid::Distribution::SpaceAround;
        case JustifyContent::SpaceEvenly: return grid::Distribution::SpaceEvenly;
        }
        return grid::Distribution::Start;
    }

    static grid::Distribution distribution_of(css::AlignContent align)
    {
        using css::AlignContent;
        switch (align) {
        case AlignContent::Stretch: return grid::Distribution::Stretch;
        case AlignContent::FlexStart: return grid::Distribution::Start;
        case AlignContent::FlexEnd: return grid::Distribution::End;
        case AlignContent::Center: return grid::Distribution::Center;
        case AlignContent::SpaceBetween: return grid::Distribution::SpaceBetween;
        case AlignContent::SpaceAround: return grid::Distribution::SpaceAround;
        case AlignContent::SpaceEvenly: return grid::Distribution::SpaceEvenly;
        }
        return grid::Distribution::Start;
    }

    // Where the items go: their lines resolved and the rest auto-placed.
    static grid::PlacedGrid place_grid(std::vector<GridItem>& items, AxisTracks const& columns,
        AxisTracks const& rows, css::GridAutoFlow flow)
    {
        std::vector<grid::ItemPlacement> placements;
        placements.reserve(items.size());
        for (GridItem const& item : items) {
            grid::ItemPlacement placement;
            if (item.element) {
                placement.rows = grid::resolve_lines(item.style->grid_row_start, item.style->grid_row_end, rows.lines);
                placement.columns = grid::resolve_lines(item.style->grid_column_start,
                    item.style->grid_column_end, columns.lines);
            }
            placements.push_back(placement);
        }
        grid::PlacedGrid placed = grid::place_items(placements, rows.lines.tracks(), columns.lines.tracks(), flow);
        for (std::size_t i = 0; i < items.size(); ++i)
            items[i].area = placed.areas[i];
        return placed;
    }

    // An item's contributions along the columns: its outer min-content,
    // max-content and minimum sizes (percentages of the area count as
    // zero until the area is known).
    // The height of an item's area when the rows it spans are all fixed,
    // gutters included; nothing when any of them is not.
    static std::optional<float> fixed_row_room(GridItem const& item, std::vector<grid::Track> const& rows, float gap)
    {
        float room = 0;
        for (int i = item.area.row_start; i < item.area.row_end; ++i) {
            if (i < 0 || i >= static_cast<int>(rows.size()))
                return std::nullopt;
            grid::Track const& track = rows[static_cast<std::size_t>(i)];
            if (track.min.kind != grid::Breadth::Kind::Fixed || track.max.kind != grid::Breadth::Kind::Fixed
                || track.min.value != track.max.value)
                return std::nullopt;
            room += track.min.value;
        }
        return room + gap * static_cast<float>(std::max(0, item.area.row_end - item.area.row_start - 1));
    }

    // `row_room`: the height of the item's area when its rows are all
    // fixed, which is the room an item that reads at right angles to the
    // grid has for its lines (css-grid-2 §6.5, css-writing-modes-4 §7.3).
    grid::Contribution column_contribution(GridItem const& item, std::optional<float> row_room = std::nullopt) const
    {
        grid::Contribution contribution;
        contribution.start = item.area.column_start;
        contribution.end = item.area.column_end;
        Intrinsic intrinsic;
        if (item.element && row_room && item.style->width.is_auto() && !shows_replaced(*item.element)
            && physical(item.style)->writing_mode != frame_mode) {
            ComputedStyle const& s = *item.style;
            float const down = resolve(s.margin_top, 0) + resolve(s.margin_bottom, 0) + resolve(s.padding_top, 0)
                + resolve(s.padding_bottom, 0) + s.border_top.width + s.border_bottom.width;
            float const across = resolve(s.margin_left, 0) + resolve(s.margin_right, 0) + resolve(s.padding_left, 0)
                + resolve(s.padding_right, 0) + s.border_left.width + s.border_right.width;
            std::optional<float> lines = definite_height_of(s, std::nullopt, down - resolve(s.margin_top, 0)
                - resolve(s.margin_bottom, 0));
            if (!lines)
                lines = std::max(0.0f, *row_room - down);
            float const outer
                = orthogonal_block_extent(*item.element, physical(item.style)->writing_mode, lines, 0) + across;
            intrinsic = { outer, outer };
        } else {
            // A percentage height in it is of its area's (css-grid-2 §6.1).
            MeasuringHeight const area(measuring_height, row_room);
            intrinsic = item.element ? block_intrinsic(*item.element, *item.style) : inline_intrinsic(item.inline_items);
        }
        contribution.min_content = intrinsic.min;
        contribution.max_content = intrinsic.max;
        contribution.minimum = intrinsic.min;
        if (item.element) {
            // The automatic minimum is the min-content size (a written
            // width stands in for it), unless the box clips its overflow
            // or writes a minimum.
            ComputedStyle const& s = *item.style;
            float const margins = resolve(s.margin_left, 0) + resolve(s.margin_right, 0);
            float const inner_edges = resolve(s.padding_left, 0) + resolve(s.padding_right, 0)
                + s.border_left.width + s.border_right.width;
            float const edges = margins + inner_edges;
            contribution.automatic_minimum = s.min_width.kind != LengthPercent::Kind::Px;
            if (s.min_width.kind == LengthPercent::Kind::Px)
                contribution.minimum
                    = as_content_size(s, s.min_width.value, inner_edges) + edges;
            else if (s.overflow != css::Overflow::Visible)
                contribution.minimum = edges;
        }
        return contribution;
    }

    // Whether an item keeps its own size under a normal alignment: a
    // picture, an embedded box or a control does (a <button> too: HTML
    // §15.5.2 has it align as a replaced element would); a block stretches.
    bool keeps_own_size(GridItem const& item) const
    {
        return item.element && !item.generated && (shows_replaced(*item.element) || is_control(*item.element));
    }

    // Settles an item's content width and where its margin box starts
    // across an area this wide: stretched to it, sized as written, or
    // shrink-to-fit and placed by justify-self (auto margins take the
    // free space first).
    // css-align-3 §9 across the page, for a grid's items or a grid lanes
    // container's column lanes: `widths` are the items' area widths, and an
    // item's column_start names the column (or lane) it shares in.
    void share_column_baselines(std::vector<GridItem>& items, std::vector<float> const& widths,
        ComputedStyle const& style, float content_width, int list_depth) const
    {
        // css-align-3 §9 across the page: the items of a column aligned by
        // justify-self: baseline share a baseline that runs down it. A
        // vertical item's is its first line's; a horizontal one, which has
        // none across, has one synthesized at its left border edge (the
        // line-under edge of vertical-lr, the mode assumed for it; its right
        // under rtl, read as vertical-rl). Items whose lines stack rightwards
        // and those whose lines stack leftwards want opposite sides, so each
        // kind is a group of its own (§9.2), packed to its own start: the
        // left, or the right.
        if (frame_mode == css::WritingMode::HorizontalTb) {
            struct Sharing {
                std::size_t index;
                float from_start; // margin-box start edge to the baseline
                float margin_box;
                bool own; // a baseline of its own, not synthesized
            };
            std::map<std::pair<int, bool>, std::vector<Sharing>> columns_sharing;
            for (std::size_t i = 0; i < items.size(); ++i) {
                GridItem const& item = items[i];
                if (!item.element)
                    continue;
                ComputedStyle const& is = *item.style;
                css::AlignItems const folded = is.justify_self == css::AlignItems::Auto ? style.justify_items : is.justify_self;
                bool const last = is.justify_self_word.keyword != css::AlignmentKeyword::Auto ? is.justify_self_word.last : false;
                if (folded != css::AlignItems::Baseline || last)
                    continue;
                css::WritingMode const mode = physical(item.style)->writing_mode;
                bool const vertical = css::is_vertical(mode);
                // Lines stacking leftwards: vertical-rl and sideways-rl; a
                // horizontal item reads as vertical-rl under rtl.
                bool const stack_left = vertical ? css::blocks_run_left(mode) : is.direction == css::Direction::Rtl;
                float const margin_left = resolve(is.margin_left, content_width);
                float const margin_right = resolve(is.margin_right, content_width);
                float const border_box = item.content_width + resolve(is.padding_left, content_width)
                    + resolve(is.padding_right, content_width) + is.border_left.width + is.border_right.width;
                float const margin_box = margin_left + border_box + margin_right;
                std::optional<float> baseline_x;
                if (vertical && (is.used_contain() & ComputedStyle::contain_layout) == 0)
                    baseline_x = measure_item_vertical_baseline(*item.element, is, item.content_width, content_width,
                        list_depth, stack_left);
                // Synthesized at the line-under edge: the left border edge
                // of a vertical box (its ascenders face the right).
                float const at = baseline_x.value_or(margin_left);
                float const from_start = stack_left ? margin_box - at : at;
                columns_sharing[{ item.area.column_start, stack_left }].push_back({ i, from_start, margin_box, baseline_x.has_value() });
            }
            for (auto const& [key, group] : columns_sharing) {
                // A column of boxes none of which has a baseline across it
                // has nothing to share: each keeps the start, as browsers
                // draw it (the grid lanes references hold them so).
                if (std::none_of(group.begin(), group.end(), [](Sharing const& member) { return member.own; }))
                    continue;
                float furthest = 0;
                for (Sharing const& member : group)
                    furthest = std::max(furthest, member.from_start);
                bool const stack_left = key.second;
                for (Sharing const& member : group) {
                    GridItem& item = items[member.index];
                    float const shift = furthest - member.from_start;
                    float const free = widths[member.index] - member.margin_box;
                    item.x_offset = stack_left ? free - shift : shift;
                }
            }
    }
    }

    void size_grid_item_width(GridItem& item, float area_width, ComputedStyle const& container,
        std::optional<float> settled_content = std::nullopt) const
    {
        if (!item.element) {
            // A run of text is an item of its own (css-grid-2 §4), aligned
            // as the container's justify-items says: across its area unless
            // that names a side or the middle, where it is as wide as its
            // words and no wider than the area lets them be.
            bool const rtl = container.direction == css::Direction::Rtl;
            SelfPlace place = self_place(container.justify_items_word.keyword, container.justify_items, false, rtl, rtl);
            item.content_width = area_width;
            item.x_offset = 0;
            if (place == SelfPlace::Normal || place == SelfPlace::Stretch)
                return;
            if (place == SelfPlace::Baseline)
                place = rtl ? SelfPlace::High : SelfPlace::Low;
            if (place == SelfPlace::LastBaseline)
                place = rtl ? SelfPlace::Low : SelfPlace::High;
            Intrinsic const intrinsic = inline_intrinsic(item.inline_items);
            item.content_width = settled_content.value_or(std::min(intrinsic.max, std::max(intrinsic.min, area_width)));
            if (place == SelfPlace::Center)
                item.x_offset = (area_width - item.content_width) / 2;
            else if (place == SelfPlace::High)
                item.x_offset = area_width - item.content_width;
            return;
        }
        ComputedStyle const& s = *item.style;
        bool const auto_left = s.margin_left.is_auto();
        bool const auto_right = s.margin_right.is_auto();
        float const margin_left = resolve(s.margin_left, area_width);
        float const margin_right = resolve(s.margin_right, area_width);
        float const edges = resolve(s.padding_left, area_width) + resolve(s.padding_right, area_width)
            + s.border_left.width + s.border_right.width;
        // The alignment as written, settled into a physical end: the area
        // is mirrored whole for a right-to-left grid, but where the item
        // sits inside it is settled here, in physical offsets, so start is
        // the right of its area there, and left and right stay put.
        bool const own_word = s.justify_self_word.keyword != css::AlignmentKeyword::Auto;
        css::AlignItems const folded = s.justify_self == css::AlignItems::Auto ? container.justify_items : s.justify_self;
        bool const rtl = container.direction == css::Direction::Rtl;
        SelfPlace place = self_place(own_word ? s.justify_self_word.keyword : container.justify_items_word.keyword, folded,
            own_word ? s.justify_self_word.last : false, rtl, s.direction == css::Direction::Rtl);
        SelfPlace const start = rtl ? SelfPlace::High : SelfPlace::Low;
        bool const own_size = keeps_own_size(item);
        // An item that keeps its own size (a picture, a control) stands at
        // the start under normal alignment, and stretches when stretch is
        // written (css-align-3 §6.1); an item with a width of its own has
        // nothing to stretch and stands at the start of its area instead.
        if (place == SelfPlace::Normal)
            place = own_size ? start : SelfPlace::Stretch;
        if (place == SelfPlace::Baseline)
            place = start;
        if (place == SelfPlace::LastBaseline)
            place = rtl ? SelfPlace::Low : SelfPlace::High;
        if (place == SelfPlace::Stretch && (!s.width.is_auto() || s.width.is_content_size()))
            place = start;
        css::AlignItems const justify = place == SelfPlace::Stretch ? css::AlignItems::Stretch
            : place == SelfPlace::Center                            ? css::AlignItems::Center
            : place == SelfPlace::High                              ? css::AlignItems::FlexEnd
                                                                    : css::AlignItems::FlexStart;
        float const available = std::max(0.0f, area_width - margin_left - margin_right - edges);
        float content;
        item.stretched_width = false;
        if (settled_content) {
            content = *settled_content;
        } else if (!s.width.is_auto()) {
            content = clamp_width(s, as_content_size(s, resolve(s.width, area_width), edges), area_width, edges);
        } else if (s.width.is_content_size()) {
            // min-content, max-content or fit-content (css-sizing-3 §3.1):
            // the box's own measures, never the area's stretch.
            Intrinsic const intrinsic = intrinsic_widths(*item.element, s);
            float const sized = s.width.kind == LengthPercent::Kind::MinContent ? intrinsic.min
                : s.width.kind == LengthPercent::Kind::MaxContent             ? intrinsic.max
                                                                              : std::min(std::max(intrinsic.min, available), intrinsic.max);
            content = clamp_width(s, sized, area_width, edges);
        } else if (justify == css::AlignItems::Stretch && !auto_left && !auto_right) {
            content = clamp_width(s, available, area_width, edges);
            item.stretched_width = own_size;
        } else {
            Intrinsic const intrinsic = intrinsic_widths(*item.element, s);
            content
                = clamp_width(s, std::min(std::max(intrinsic.min, available), intrinsic.max), area_width, edges);
        }
        float const free = area_width - (margin_left + edges + content + margin_right);
        float offset = 0;
        if (auto_left && auto_right)
            offset = std::max(0.0f, free) / 2;
        else if (auto_left)
            offset = std::max(0.0f, free);
        else if (!auto_right && free < 0 && (own_word ? s.justify_self_word : container.justify_items_word).safe)
            offset = rtl ? free : 0.0f; // `safe`: an item that does not fit its area starts at its start (css-align-3 §4.4)
        else if (!auto_right && justify == css::AlignItems::FlexEnd)
            offset = free;
        else if (!auto_right && justify == css::AlignItems::Center)
            offset = free / 2;
        item.content_width = content;
        item.x_offset = offset;
    }

    // An item's content height at its settled width.
    float grid_item_height(GridItem const& item, float area_width, int list_depth) const
    {
        // A picture stretched across its area is as tall as its ratio makes
        // that width, when its height is auto.
        if (item.stretched_width && item.element && item.style->height.is_auto()) {
            if (std::optional<float> const ratio = picture_ratio(*item.element, *item.style, area_width); ratio && *ratio > 0)
                return item.content_width / *ratio;
        }
        return measure_item_height(item.element, *item.style, item.inline_items, item.generated,
            item.content_width, area_width, list_depth);
    }

    // An item's contribution along the rows: its outer height at its width.
    grid::Contribution row_contribution(GridItem const& item, float area_width) const
    {
        grid::Contribution contribution;
        contribution.start = item.area.row_start;
        contribution.end = item.area.row_end;
        // A baseline-aligned item pushed down its area asks the row for that
        // room too: the row then measures the furthest baseline plus the
        // deepest descent below one, which is what a shared baseline needs.
        float outer = item.measured_height + item.baseline_shift;
        float minimum = outer;
        if (item.element) {
            ComputedStyle const& s = *item.style;
            float const edges = resolve(s.margin_top, area_width) + resolve(s.margin_bottom, area_width)
                + resolve(s.padding_top, area_width) + resolve(s.padding_bottom, area_width)
                + s.border_top.width + s.border_bottom.width;
            outer += edges;
            minimum = outer;
            contribution.automatic_minimum = s.min_height.kind != LengthPercent::Kind::Px;
            if (s.min_height.kind == LengthPercent::Kind::Px)
                minimum = s.min_height.value + edges;
            else if (s.overflow != css::Overflow::Visible)
                minimum = edges;
        }
        contribution.minimum = minimum;
        contribution.min_content = outer;
        contribution.max_content = outer;
        return contribution;
    }

    // Lays an item out in its area: across it as the column pass settled,
    // down it by align-self — stretched to the area's height, sized as
    // written, or its own height placed (auto margins first).
    // How a grid item sits down its area: its own align-self, else the
    // container's align-items. Asked in two places — once to gather the
    // baselines a row shares, once to place the item — so it is one answer.
    static css::AlignItems grid_block_alignment(ComputedStyle const& item, ComputedStyle const& container)
    {
        return item.align_self == css::AlignItems::Auto ? container.align_items : item.align_self;
    }

    // The automatic minimum height of an item stretched down its rows
    // (css-grid-2 §6.6): its content height, when it writes no min-height,
    // does not clip its overflow, spans a row whose minimum is auto (and
    // no flexible row, if it spans several), and not only rows of a fixed
    // maximum, which cap it at the area. Track sizing already makes rows
    // that tall; a grid sized as if empty (size containment) does not.
    std::optional<float> automatic_minimum_height(GridItem const& item, std::vector<grid::Track> const& rows) const
    {
        if (!item.element || !item.style->min_height.is_auto() || item.style->overflow != css::Overflow::Visible)
            return std::nullopt;
        int const start = std::max(0, item.area.row_start);
        int const end = std::min(static_cast<int>(rows.size()), item.area.row_end);
        bool auto_minimum = false;
        bool flexible = false;
        bool all_fixed_maximum = true;
        for (int row = start; row < end; ++row) {
            grid::Track const& track = rows[static_cast<std::size_t>(row)];
            auto_minimum = auto_minimum || track.min.kind == grid::Breadth::Kind::Auto;
            flexible = flexible || track.max.kind == grid::Breadth::Kind::Flex;
            all_fixed_maximum = all_fixed_maximum && track.max.kind == grid::Breadth::Kind::Fixed;
        }
        if (!auto_minimum || (end - start > 1 && flexible) || all_fixed_maximum)
            return std::nullopt;
        return item.measured_height;
    }

    // `stacking`: the area runs along a grid lanes container's stacking
    // axis, where normal alignment is the side the stacking starts from
    // (css-grid-3 §6.4): the top, or the bottom under `stacking_up`.
    void place_grid_item(GridItem const& item, float area_x, float area_y, float area_width,
        float area_height, ComputedStyle const& container, int list_depth, Box& parent,
        std::optional<float> minimum_height = std::nullopt, bool stacking = false, bool stacking_up = false) const
    {
        FloatContext scratch_floats;
        float const x = area_x + item.x_offset;
        if (!item.element) {
            Box box;
            box.x = x;
            box.y = area_y;
            box.width = item.content_width;
            box.height = layout_lines(item.inline_items, *item.style, x, area_y, item.content_width, box,
                scratch_floats, list_depth);
            // Down its area as the container's align-items says: the
            // middle or the far end, when that is what it names (a run of
            // text has no size of its own to stretch).
            css::AlignItems const align = stacking ? css::AlignItems::Normal : container.align_items;
            float const down = align == css::AlignItems::Center ? (area_height - box.height) / 2
                : align == css::AlignItems::FlexEnd             ? area_height - box.height
                                                                : 0.0f;
            if (down != 0) {
                FloatContext floats_again;
                Box placed;
                placed.x = x;
                placed.y = area_y + down;
                placed.width = item.content_width;
                placed.height = layout_lines(item.inline_items, *item.style, x, area_y + down, item.content_width, placed,
                    floats_again, list_depth);
                box = std::move(placed);
            }
            parent.children.push_back(std::move(box));
            return;
        }
        ComputedStyle const& s = *item.style;
        bool const auto_top = s.margin_top.is_auto();
        bool const auto_bottom = s.margin_bottom.is_auto();
        float const margin_top = resolve(s.margin_top, area_width);
        float const margin_bottom = resolve(s.margin_bottom, area_width);
        float const edges = resolve(s.padding_top, area_width) + resolve(s.padding_bottom, area_width)
            + s.border_top.width + s.border_bottom.width;
        css::AlignItems align = grid_block_alignment(s, container);
        bool const own_size = keeps_own_size(item);
        if (align == css::AlignItems::Normal || align == css::AlignItems::Auto)
            align = stacking && stacking_up ? css::AlignItems::FlexEnd
                : own_size || stacking      ? css::AlignItems::FlexStart
                                            : css::AlignItems::Stretch;
        if (align == css::AlignItems::Baseline)
            align = css::AlignItems::FlexStart;
        std::optional<float> content_height;
        bool stretched_height = false;
        if (std::optional<float> const written = definite_height_of(s, area_height, edges)) {
            content_height = clamp_height(s, *written, area_height, edges);
        } else if (align == css::AlignItems::Stretch && !auto_top && !auto_bottom && !s.height.is_content_size()) {
            // Under normal alignment an item that keeps its own size is at
            // the start (above); stretch written stretches it too. A height
            // written as a content keyword is a height of its own: nothing
            // stretches it.
            content_height = clamp_height(s, std::max(0.0f, area_height - margin_top - margin_bottom - edges),
                area_height, edges);
            if (minimum_height && !own_size)
                content_height = std::max(*content_height, *minimum_height);
            stretched_height = own_size;
        }
        // A picture stretched down its area and not across it is as wide as
        // its ratio makes that height, placed across by justify-self again.
        GridItem across = item;
        if (stretched_height && !item.stretched_width && s.width.is_auto() && content_height) {
            if (std::optional<float> const ratio = picture_ratio(*item.element, s, area_width); ratio && *ratio > 0)
                size_grid_item_width(across, area_width, container, *content_height * *ratio);
        }
        float const content = content_height.value_or(item.measured_height);
        float const free = area_height - (margin_top + edges + content + margin_bottom);
        float offset = 0;
        if (auto_top && auto_bottom)
            offset = std::max(0.0f, free) / 2;
        else if (auto_top)
            offset = std::max(0.0f, free);
        else if (!auto_bottom && free < 0
            && (s.align_self_word.keyword != css::AlignmentKeyword::Auto ? s.align_self_word : container.align_items_word).safe)
            offset = 0; // `safe`: an item that does not fit its area starts at its start (css-align-3 §4.4)
        else if (!auto_bottom && align == css::AlignItems::FlexEnd)
            offset = free;
        else if (!auto_bottom && align == css::AlignItems::Center)
            offset = free / 2;
        float const y = area_y + offset + margin_top + item.baseline_shift;
        if (item.generated) {
            parent.children.push_back(layout_generated_block(*item.generated, *item.element, x, y, area_width,
                scratch_floats, item.content_width, content_height));
            return;
        }
        BlockOptions options;
        options.content_width = across.content_width;
        options.content_height = content_height;
        options.stretched_width = item.stretched_width || across.content_width != item.content_width;
        options.stretched_height = stretched_height;
        options.zero_auto_margins = true;
        options.own_context = true;
        options.containing_height = area_height;
        inside_item_marker(s, options);
        Box box = layout_block(*item.element, s, area_x + across.x_offset, y, area_width, list_depth,
            scratch_floats, options);
        hang_item_marker(box, s, *item.element);
        mark_positioned(box, s, area_width, container.direction == css::Direction::Rtl);
        mark_item_layer(box, s);
        parent.children.push_back(std::move(box));
    }

    // A picture's ratio, width over height, as its own size gives it; none
    // for a box that is not a picture or a picture without a ratio.
    std::optional<float> picture_ratio(dom::Element const& element, ComputedStyle const& style,
        float containing_width) const
    {
        if (!shows_replaced(element))
            return std::nullopt;
        PageImage const image = image_for(element);
        if (!keeps_ratio(element, image.bitmap.get()))
            return std::nullopt;
        std::optional<ReplacedSize> const size = replaced_size(element, style, image.bitmap.get(), image.density,
            containing_width, std::nullopt, device_scale, represents_nothing(element), css::is_vertical(frame_mode));
        if (!size || size->height <= 0)
            return std::nullopt;
        return size->width / size->height;
    }

    // The offset and size of the tracks an item spans, collapsed ones aside.
    static std::pair<float, float> span_extent(std::vector<float> const& sizes,
        grid::TrackPositions const& positions, std::vector<grid::Track> const& tracks, int start, int end)
    {
        auto const n = static_cast<int>(sizes.size());
        start = std::clamp(start, 0, std::max(0, n - 1));
        end = std::clamp(end, start + 1, n);
        if (n == 0)
            return { 0.0f, 0.0f };
        float const from = positions.offsets[static_cast<std::size_t>(start)];
        float to = from;
        for (int t = end - 1; t >= start; --t) {
            auto const i = static_cast<std::size_t>(t);
            if (!tracks[i].collapsed) {
                to = positions.offsets[i] + sizes[i];
                break;
            }
        }
        return { from, std::max(0.0f, to - from) };
    }

    static std::optional<float> px_of(LengthPercent const& length)
    {
        if (length.kind == LengthPercent::Kind::Px)
            return length.value;
        return std::nullopt;
    }

    // Whether a track size has a percentage in it.
    static bool uses_percentage(css::TrackSize const& size)
    {
        auto const percent = [](css::TrackBreadth const& breadth) {
            return breadth.kind == css::TrackBreadth::Kind::Length
                && breadth.length.kind != LengthPercent::Kind::Px;
        };
        return percent(size.min) || percent(size.max)
            || (size.fit_content && size.fit_content->kind != LengthPercent::Kind::Px);
    }

    // Whether the rows or the row gap ask for a percentage of the height.
    static bool rows_use_percentages(ComputedStyle const& style)
    {
        if (style.row_gap.kind != LengthPercent::Kind::Px)
            return true;
        if (css::GridTrackList const* const list = style.grid_template_rows.get()) {
            for (css::GridTrackList::Track const& track : list->tracks) {
                if (uses_percentage(track.size))
                    return true;
            }
            for (css::GridTrackList::Track const& track : list->auto_repeat_tracks) {
                if (uses_percentage(track.size))
                    return true;
            }
        }
        if (style.grid_auto_rows) {
            for (css::TrackSize const& size : *style.grid_auto_rows) {
                if (uses_percentage(size))
                    return true;
            }
        }
        return false;
    }

    // The grid layout algorithm: the items and the explicit grid, their
    // placement, the column sizes, then the row sizes from the items'
    // heights at their widths, then each item in its area. Returns the
    // content height.
    // Where an explicit grid line falls in the axis, measured from the
    // container's content edge: the offset of the track that starts there,
    // or the far edge of the last track that has a size.
    static float line_position(std::vector<float> const& sizes, grid::TrackPositions const& positions,
        std::vector<grid::Track> const& tracks, int line)
    {
        auto const n = static_cast<int>(sizes.size());
        if (n == 0)
            return 0;
        if (line <= 0)
            return positions.offsets[0];
        if (line < n)
            return positions.offsets[static_cast<std::size_t>(line)];
        for (int t = n - 1; t >= 0; --t) {
            auto const i = static_cast<std::size_t>(t);
            if (!tracks[i].collapsed)
                return positions.offsets[i] + sizes[i];
        }
        return positions.offsets[0];
    }

    // css-grid-2 §9: an absolutely positioned child of a grid container is
    // not a grid item, but when the container is also its containing block
    // its placement still names a grid area, and that area is what it is
    // laid out in. A property that names a line the grid does not have —
    // outside the implicit grid the in-flow items made — counts as auto,
    // and an auto edge stays on the container's padding edge.
    struct AbsEdges {
        std::optional<int> start; // an index into the implicit grid's lines
        std::optional<int> end;
    };

    static AbsEdges abspos_edges(css::GridLine const& start, css::GridLine const& end,
        grid::AxisLines const& lines, int offset, std::size_t track_count)
    {
        AbsEdges edges;
        bool const start_auto = start.is_auto();
        bool const end_auto = end.is_auto();
        if (start_auto && end_auto)
            return edges;
        grid::AxisPlacement const placement = grid::resolve_lines(start, end, lines);
        auto const line_in_grid = [&](std::optional<int> line) -> std::optional<int> {
            if (!line)
                return std::nullopt; // a lone span has nothing to span from
            int const index = offset + *line;
            if (index < 0 || index > static_cast<int>(track_count))
                return std::nullopt; // no such line: the property counts as auto
            return index;
        };
        if (!start_auto)
            edges.start = line_in_grid(placement.start);
        if (!end_auto)
            edges.end = line_in_grid(placement.end);
        return edges;
    }

    // Hands each absolutely positioned child of a grid container that this
    // container contains the grid area its placement names.
    void give_grid_areas(dom::Element const& container, float content_x, float content_y,
        float content_width, bool rtl, AxisTracks const& columns, std::vector<float> const& column_sizes,
        grid::TrackPositions const& column_positions, std::vector<grid::Track> const& column_tracks,
        int column_offset, AxisTracks const& rows, std::vector<float> const& row_sizes,
        grid::TrackPositions const& row_positions, std::vector<grid::Track> const& row_tracks,
        int row_offset) const
    {
        if (absolute_stack.empty() || absolute_stack.back().empty())
            return;
        for (OutOfFlow& box : absolute_stack.back()) {
            if (!box.element || box_parent(*box.element) != &container)
                continue;
            ComputedStyle const& s = *box.style;
            AbsEdges const across = abspos_edges(s.grid_column_start, s.grid_column_end, columns.lines,
                column_offset, column_sizes.size());
            AbsEdges const down
                = abspos_edges(s.grid_row_start, s.grid_row_end, rows.lines, row_offset, row_sizes.size());
            // Mirrored with the in-flow areas: the line the placement calls
            // its start is the box's RIGHT edge in a right-to-left grid.
            auto const edge = [&](int line) {
                float const at = line_position(column_sizes, column_positions, column_tracks, line);
                return content_x + (rtl ? content_width - at : at);
            };
            if (across.start) {
                (rtl ? box.area_right : box.area_left) = edge(*across.start);
            }
            if (across.end) {
                (rtl ? box.area_left : box.area_right) = edge(*across.end);
            }
            if (down.start)
                box.area_top = content_y + line_position(row_sizes, row_positions, row_tracks, *down.start);
            if (down.end)
                box.area_bottom = content_y + line_position(row_sizes, row_positions, row_tracks, *down.end);
        }
    }

    // A subgrid's own items, placed in its grid: the axes it subgrids have
    // the tracks it spans in its parent, the others its own template's.
    struct SubgridChildren {
        std::vector<GridItem> items;
        grid::PlacedGrid placed;
        AxisTracks columns;
    };

    SubgridChildren subgrid_children(GridItem const& subgrid, LineNames const* column_names = nullptr,
        LineNames const* row_names = nullptr) const
    {
        ComputedStyle const& s = *subgrid.style;
        SubgridChildren out;
        out.items = collect_grid_items(*subgrid.element, s, 0, 0, std::nullopt);
        bool const columns = subgrids(s, true);
        bool const rows = subgrids(s, false);
        int const column_count = std::max(1, subgrid.area.column_end - subgrid.area.column_start);
        int const row_count = std::max(1, subgrid.area.row_end - subgrid.area.row_start);
        css::GridAreas const* const areas = s.grid_template_areas.get();
        out.columns = columns ? subgrid_axis(s.grid_template_columns.get(), column_count, column_names)
                              : explicit_tracks(s.grid_template_columns.get(), areas, true, std::nullopt, std::nullopt,
                                    std::nullopt, resolve(s.column_gap, 0), s.grid_auto_columns.get());
        AxisTracks const row_axis = rows ? subgrid_axis(s.grid_template_rows.get(), row_count, row_names)
                                         : explicit_tracks(s.grid_template_rows.get(), areas, false, std::nullopt,
                                               std::nullopt, std::nullopt, resolve(s.row_gap, 0), s.grid_auto_rows.get());
        out.placed = place_grid(out.items, out.columns, row_axis, s.grid_auto_flow);
        clamp_to_subgrid(out.items, out.placed, columns ? std::optional<int>(column_count) : std::nullopt,
            rows ? std::optional<int>(row_count) : std::nullopt);
        return out;
    }

    // What a subgrid adds to its items' contributions at its edges in one
    // axis (§9.3): its margin, border and padding on the outer sides, and
    // half the difference between its gap and its parent's beside each
    // inner line.
    struct SubgridEdges {
        float start = 0;
        float end = 0;
        float half_gap = 0;
        float gap = 0; // its own
    };

    static SubgridEdges subgrid_edges(ComputedStyle const& s, bool columns, float parent_gap)
    {
        SubgridEdges edges;
        if (columns) {
            edges.start = resolve(s.margin_left, 0) + s.border_left.width + resolve(s.padding_left, 0);
            edges.end = resolve(s.margin_right, 0) + s.border_right.width + resolve(s.padding_right, 0);
            edges.gap = s.column_gap_normal ? parent_gap : resolve(s.column_gap, 0);
        } else {
            edges.start = resolve(s.margin_top, 0) + s.border_top.width + resolve(s.padding_top, 0);
            edges.end = resolve(s.margin_bottom, 0) + s.border_bottom.width + resolve(s.padding_bottom, 0);
            edges.gap = s.row_gap_normal ? parent_gap : resolve(s.row_gap, 0);
        }
        edges.half_gap = (edges.gap - parent_gap) / 2;
        return edges;
    }

    // Moves a contribution from a subgrid's tracks to its parent's,
    // widened by the subgrid's edges where it touches them.
    static grid::Contribution lifted(grid::Contribution c, SubgridEdges const& edges, int count, int first)
    {
        float const by = (c.start <= 0 ? edges.start : edges.half_gap) + (c.end >= count ? edges.end : edges.half_gap);
        c.minimum = std::max(0.0f, c.minimum + by);
        c.min_content = std::max(0.0f, c.min_content + by);
        c.max_content = std::max(0.0f, c.max_content + by);
        c.start += first;
        c.end += first;
        return c;
    }

    // §9.3: a subgrid with no item at an edge still asks its edge track
    // for its margin, border and padding there, as an empty item would.
    static void add_edge_items(std::vector<grid::Contribution>& out, SubgridEdges const& edges, int count, int first)
    {
        grid::Contribution start;
        start.start = first;
        start.end = first + 1;
        start.minimum = start.min_content = start.max_content = std::max(0.0f, edges.start);
        out.push_back(start);
        grid::Contribution end;
        end.start = first + count - 1;
        end.end = first + count;
        end.minimum = end.min_content = end.max_content = std::max(0.0f, edges.end);
        out.push_back(end);
    }

    // §9.3: a subgrid's items size its parent's columns, nested subgrids'
    // items too, as contributions to the parent's tracks.
    std::vector<grid::Contribution> subgrid_column_contributions(GridItem const& subgrid, float parent_gap,
        LineNames const* names = nullptr) const
    {
        SubgridChildren const children = subgrid_children(subgrid, names);
        int const count = std::max(1, subgrid.area.column_end - subgrid.area.column_start);
        SubgridEdges const edges = subgrid_edges(*subgrid.style, true, parent_gap);
        std::vector<grid::Contribution> out;
        for (GridItem const& kid : children.items) {
            std::vector<grid::Contribution> own;
            if (kid.element && subgrids(*kid.style, true)) {
                LineNames const kid_names = inherited_names(children.columns.lines, children.placed.column_offset,
                    kid.area.column_start, kid.area.column_end - kid.area.column_start);
                own = subgrid_column_contributions(kid, edges.gap, &kid_names);
            }
            else
                own.push_back(column_contribution(kid));
            for (grid::Contribution const& c : own)
                out.push_back(lifted(c, edges, count, subgrid.area.column_start));
        }
        add_edge_items(out, edges, count, subgrid.area.column_start);
        return out;
    }

    // §9.3 down the page: a subgrid's items at their widths — the parent's
    // columns when it subgrids them too, else its own, sized in its
    // content box — size its parent's rows.
    std::vector<grid::Contribution> subgrid_row_contributions(GridItem const& subgrid, float subgrid_width,
        float parent_column_gap, float parent_row_gap, std::vector<float> const& column_sizes,
        grid::TrackPositions const& column_positions, std::vector<grid::Track> const& column_tracks,
        int list_depth, LineNames const* column_names = nullptr, LineNames const* row_names = nullptr) const
    {
        SubgridChildren children = subgrid_children(subgrid, column_names, row_names);
        ComputedStyle const& s = *subgrid.style;
        std::vector<float> widths(children.items.size(), 0.0f);
        if (subgrids(s, true)) {
            SubgridEdges const across = subgrid_edges(s, true, parent_column_gap);
            int const count = std::max(1, subgrid.area.column_end - subgrid.area.column_start);
            for (std::size_t k = 0; k < children.items.size(); ++k) {
                grid::Area const& area = children.items[k].area;
                float width = span_extent(column_sizes, column_positions, column_tracks,
                    subgrid.area.column_start + area.column_start, subgrid.area.column_start + area.column_end).second;
                width -= (area.column_start <= 0 ? across.start : across.half_gap)
                    + (area.column_end >= count ? across.end : across.half_gap);
                widths[k] = std::max(0.0f, width);
            }
        } else {
            float const inner = std::max(0.0f, subgrid_width - subgrid_edges(s, true, 0).start - subgrid_edges(s, true, 0).end);
            float const gap = resolve(s.column_gap, inner);
            // Its own columns, their percentages of its content width.
            AxisTracks const own = explicit_tracks(s.grid_template_columns.get(), s.grid_template_areas.get(), true,
                inner, std::nullopt, std::nullopt, gap, s.grid_auto_columns.get());
            std::vector<grid::Track> tracks = implicit_tracks(own, children.placed.columns,
                children.placed.column_offset, s.grid_auto_columns.get(), inner);
            grid::SizingInput input;
            input.tracks = tracks;
            for (GridItem const& kid : children.items)
                input.items.push_back(column_contribution(kid));
            input.available = inner;
            input.gap = gap;
            input.stretch = s.justify_content == css::JustifyContent::Normal || s.justify_content == css::JustifyContent::Stretch;
            std::vector<float> const sizes = grid::size_tracks(input);
            std::vector<bool> collapsed(sizes.size(), false);
            grid::TrackPositions const positions
                = grid::distribute_tracks(sizes, collapsed, gap, inner, distribution_of(s.justify_content), s.justify_content_word.safe);
            for (std::size_t k = 0; k < children.items.size(); ++k) {
                grid::Area const& area = children.items[k].area;
                widths[k] = span_extent(sizes, positions, tracks, area.column_start, area.column_end).second;
            }
        }
        int const count = std::max(1, subgrid.area.row_end - subgrid.area.row_start);
        SubgridEdges const down = subgrid_edges(s, false, parent_row_gap);
        std::vector<grid::Contribution> out;
        for (std::size_t k = 0; k < children.items.size(); ++k) {
            GridItem& kid = children.items[k];
            size_grid_item_width(kid, widths[k], s);
            kid.measured_height = grid_item_height(kid, widths[k], list_depth);
            out.push_back(lifted(row_contribution(kid, widths[k]), down, count, subgrid.area.row_start));
        }
        add_edge_items(out, down, count, subgrid.area.row_start);
        return out;
    }

    // The tracks a parent gives a subgrid in one axis: its own tracks over
    // the subgrid's span, less half the gap difference beside inner lines,
    // measured from the subgrid's content edge and kept inside its content
    // box. `area_start` is where the subgrid's margin box starts.
    static SubgridAxis subgrid_tracks_for(GridItem const& subgrid, bool columns, float area_start, float parent_gap,
        std::vector<float> const& sizes, grid::TrackPositions const& positions, float content_size)
    {
        SubgridEdges const edges = subgrid_edges(*subgrid.style, columns, parent_gap);
        int const first = columns ? subgrid.area.column_start : subgrid.area.row_start;
        int const count = std::max(1, (columns ? subgrid.area.column_end : subgrid.area.row_end) - first);
        float const content_start = area_start + edges.start;
        SubgridAxis axis;
        for (int k = 0; k < count; ++k) {
            auto const t = static_cast<std::size_t>(first + k);
            float start = t < positions.offsets.size() ? positions.offsets[t] : 0.0f;
            float end = start + (t < sizes.size() ? sizes[t] : 0.0f);
            if (k > 0)
                start += edges.half_gap;
            if (k < count - 1)
                end -= edges.half_gap;
            start = std::clamp(start - content_start, 0.0f, content_size);
            end = std::clamp(end - content_start, start, content_size);
            axis.starts.push_back(start);
            axis.ends.push_back(end);
        }
        return axis;
    }

    float layout_grid(dom::Element const& container, ComputedStyle const& style, float content_x,
        float content_y, float content_width, Box& fragment, int list_depth,
        std::optional<float> own_height) const
    {
        if (style.grid_lanes)
            return layout_grid_lanes(container, style, content_x, content_y, content_width, fragment, list_depth,
                own_height);
        std::vector<GridItem> items = collect_grid_items(container, style, content_x, content_y, content_width);
        bool const rtl = style.direction == css::Direction::Rtl;
        // A subgrid's tracks in the axes it subgrids, as its parent gave
        // them (copied: laying out the items may give their own).
        std::optional<SubgridAxis> given_columns;
        std::optional<SubgridAxis> given_rows;
        if (auto const frame = subgrid_frames.find(&container); frame != subgrid_frames.end()) {
            if (subgrids(style, true))
                given_columns = frame->second.columns;
            if (subgrids(style, false))
                given_rows = frame->second.rows;
        }
        auto const given_count = [](std::optional<SubgridAxis> const& axis) {
            return axis ? std::optional<int>(static_cast<int>(axis->starts.size())) : std::nullopt;
        };
        float const column_gap = resolve(style.column_gap, content_width);
        float const row_gap = resolve(style.row_gap, own_height.value_or(0.0f));
        css::GridAreas const* const areas = style.grid_template_areas.get();
        AxisTracks const columns = given_columns
            ? subgrid_axis(style.grid_template_columns.get(), *given_count(given_columns), &given_columns->names)
            : explicit_tracks(style.grid_template_columns.get(), areas, true, content_width, std::nullopt,
                  std::nullopt, column_gap, style.grid_auto_columns.get());
        AxisTracks const rows = given_rows
            ? subgrid_axis(style.grid_template_rows.get(), *given_count(given_rows), &given_rows->names)
            : explicit_tracks(style.grid_template_rows.get(), areas, false, own_height,
                  own_height ? std::nullopt : px_of(style.max_height),
                  own_height ? std::nullopt : px_of(style.min_height), row_gap, style.grid_auto_rows.get());
        grid::PlacedGrid placed = place_grid(items, columns, rows, style.grid_auto_flow);
        if (given_columns || given_rows)
            clamp_to_subgrid(items, placed, given_count(given_columns), given_count(given_rows));
        // The tracks a parent gave: their sizes, and their offsets from the
        // content edge.
        auto const given_sizes = [](SubgridAxis const& axis) {
            std::vector<float> sizes;
            for (std::size_t k = 0; k < axis.starts.size(); ++k)
                sizes.push_back(std::max(0.0f, axis.ends[k] - axis.starts[k]));
            return sizes;
        };
        auto const given_positions = [](SubgridAxis const& axis) {
            grid::TrackPositions positions;
            positions.offsets = axis.starts;
            positions.extent = axis.ends.empty() ? 0.0f : axis.ends.back();
            return positions;
        };

        std::vector<grid::Track> column_tracks = implicit_tracks(columns, placed.columns, placed.column_offset,
            style.grid_auto_columns.get(), content_width);
        collapse_empty(column_tracks, columns, placed.column_offset, items, true);

        // Columns. An item that reads at right angles to the grid lays its
        // lines along the rows, and when the rows it spans are all fixed
        // that is the room they have.
        std::vector<grid::Track> const fixed_rows = implicit_tracks(rows, placed.rows, placed.row_offset,
            style.grid_auto_rows.get(), own_height);
        std::vector<std::optional<float>> row_rooms;
        for (GridItem const& item : items)
            row_rooms.push_back(fixed_row_room(item, fixed_rows, row_gap));
        grid::SizingInput column_input;
        column_input.tracks = column_tracks;
        // Size containment across sized the container as if empty (its
        // intrinsic widths); its columns are still sized with the items.
        for (std::size_t i = 0; i < items.size(); ++i)
            column_input.items.push_back(column_contribution(items[i], row_rooms[i]));
        // A subgrid asks nothing of the columns itself; its items do (§9.3).
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (!items[i].element || !subgrids(*items[i].style, true))
                continue;
            column_input.items[i] = emptied(column_input.items[i]);
            LineNames const names = inherited_names(columns.lines, placed.column_offset, items[i].area.column_start,
                items[i].area.column_end - items[i].area.column_start);
            for (grid::Contribution const& c : subgrid_column_contributions(items[i], column_gap, &names))
                column_input.items.push_back(c);
        }
        column_input.available = content_width;
        column_input.gap = column_gap;
        column_input.stretch = style.justify_content == css::JustifyContent::Normal
            || style.justify_content == css::JustifyContent::Stretch;
        std::vector<bool> column_collapsed;
        for (grid::Track const& track : column_tracks)
            column_collapsed.push_back(track.collapsed);
        std::vector<float> column_sizes;
        grid::TrackPositions column_positions;
        std::vector<float> widths(items.size(), 0.0f);
        // The columns, then the items' widths and their heights at those
        // widths, and the baselines the rows share — once, and again when
        // the rows' sizes change what an item asks of the columns.
        auto const columns_pass = [&] {
        if (given_columns) {
            column_sizes = given_sizes(*given_columns);
            column_positions = given_positions(*given_columns);
        } else {
            column_sizes = grid::size_tracks(column_input);
            column_positions = grid::distribute_tracks(column_sizes, column_collapsed,
                column_gap, content_width, distribution_of(style.justify_content), style.justify_content_word.safe);
        }
        for (std::size_t i = 0; i < items.size(); ++i) {
            GridItem& item = items[i];
            auto const [x, width]
                = span_extent(column_sizes, column_positions, column_tracks, item.area.column_start, item.area.column_end);
            {
                // A picture sized by a percentage of its row's height takes
                // its width from that height, where it is known.
                MeasuringHeight const area(measuring_height, row_rooms[i]);
                size_grid_item_width(item, width, style);
            }
            if (item.element && subgrids(*item.style, true)) {
                // Given before the subgrid is measured, so it measures in them.
                SubgridAxis& given = subgrid_frames[item.element].columns.emplace(subgrid_tracks_for(item, true,
                    x + item.x_offset, column_gap, column_sizes, column_positions, std::max(0.0f, item.content_width)));
                given.names = inherited_names(columns.lines, placed.column_offset, item.area.column_start,
                    item.area.column_end - item.area.column_start);
            }
            item.measured_height = grid_item_height(item, width, list_depth);
            item.baseline_shift = 0;
            widths[i] = width;
        }
        // css-align-3 §9: the items of a row that are aligned by baseline
        // share one. Each is measured at the width it is about to have, the
        // furthest first baseline from the row's start edge wins, and the
        // others are pushed down to meet it, the group kept at the start as
        // the fallback alignment says. An item with no baseline across the
        // row — one that makes no line, or one whose lines run across the
        // row's axis — has one synthesized at the line-under edge of its
        // border box (css-align-3 §9.1): the block end, or the block start
        // where the frame's ascenders face its block end. A group of one has
        // nothing to meet and is left alone.
        {
            // css-grid-2 §11.4: an item whose height hangs on an intrinsically
            // sized row (a flexible one too, under an indefinite height)
            // would move the baseline that sizes that row, so it keeps its
            // fallback alignment instead. A percentage height always hangs
            // on its row; an orthogonal item's auto height is its line
            // length, which hangs on the row only where the rows may end up
            // other than the items ask, stretched by align-content.
            auto const rows_intrinsic = [&](GridItem const& item) {
                for (int r = item.area.row_start; r < item.area.row_end; ++r) {
                    if (r < 0 || r >= static_cast<int>(fixed_rows.size()))
                        return true;
                    grid::Track const& track = fixed_rows[static_cast<std::size_t>(r)];
                    if (track.min.intrinsic() || track.max.intrinsic())
                        return true;
                    if (!own_height
                        && (track.min.kind == grid::Breadth::Kind::Flex || track.max.kind == grid::Breadth::Kind::Flex))
                        return true;
                }
                return false;
            };
            auto const percentage = [](css::LengthPercent const& length) {
                return length.has_percent();
            };
            auto const cyclic = [&](GridItem const& item) {
                if (!item.element)
                    return false;
                ComputedStyle const& is = *item.style;
                bool const by_percentage = percentage(is.height) || percentage(is.min_height) || percentage(is.max_height);
                bool const by_lines = is.height.is_auto()
                    && css::is_vertical(physical(item.style)->writing_mode) != css::is_vertical(frame_mode)
                    && style.align_content == css::AlignContent::Stretch;
                return (by_percentage || by_lines) && rows_intrinsic(item);
            };
            std::map<int, std::vector<std::size_t>> sharing;
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (grid_block_alignment(*items[i].style, style) == css::AlignItems::Baseline && !cyclic(items[i]))
                    sharing[items[i].area.row_start].push_back(i);
            }
            for (auto const& [row, group] : sharing) {
                if (group.size() < 2)
                    continue;
                std::vector<std::optional<float>> ascents(group.size());
                float furthest = 0;
                bool any = false;
                for (std::size_t k = 0; k < group.size(); ++k) {
                    GridItem const& item = items[group[k]];
                    bool const orthogonal = item.element
                        && css::is_vertical(physical(item.style)->writing_mode) != css::is_vertical(frame_mode);
                    // Layout containment keeps the content's baselines in
                    // (css-contain-2 §3.3): the item has none of its own.
                    bool const contained = (item.style->used_contain() & ComputedStyle::contain_layout) != 0;
                    std::optional<float> baseline;
                    if (!orthogonal && !contained)
                        baseline = measure_item_baseline(item.element, *item.style, item.inline_items,
                            item.content_width, content_width, list_depth);
                    ComputedStyle const& is = *item.style;
                    float const border_box = item.measured_height + resolve(is.padding_top, content_width)
                        + resolve(is.padding_bottom, content_width) + is.border_top.width + is.border_bottom.width;
                    ascents[k] = resolve(item.style->margin_top, content_width)
                        + item_alignment_baseline(baseline, is, style, border_box);
                    furthest = any ? std::max(furthest, *ascents[k]) : *ascents[k];
                    any = true;
                }
                if (!any)
                    continue;
                for (std::size_t k = 0; k < group.size(); ++k) {
                    if (ascents[k])
                        items[group[k]].baseline_shift = furthest - *ascents[k];
                }
            }
        }
        share_column_baselines(items, widths, style, content_width, list_depth);
        };
        columns_pass();

        // Rows: sized within the container's definite height, else to their
        // content. A percentage row or row gap under an indefinite height
        // counts as auto (and zero) while the content height is found, then
        // resolves against that height and the rows are sized again in it.
        struct RowPass {
            float gap = 0;
            std::vector<grid::Track> tracks;
            std::vector<float> sizes;
            grid::TrackPositions positions;
        };
        auto const size_rows = [&](std::optional<float> height, bool as_empty = false) {
            RowPass pass;
            if (given_rows) {
                pass.tracks = rows.tracks;
                pass.sizes = given_sizes(*given_rows);
                pass.positions = given_positions(*given_rows);
                return pass;
            }
            pass.gap = resolve(style.row_gap, height.value_or(0.0f));
            AxisTracks const axis = explicit_tracks(style.grid_template_rows.get(), areas, false, height,
                height ? std::nullopt : px_of(style.max_height), height ? std::nullopt : px_of(style.min_height),
                pass.gap, style.grid_auto_rows.get());
            pass.tracks = implicit_tracks(axis, placed.rows, placed.row_offset, style.grid_auto_rows.get(), height);
            collapse_empty(pass.tracks, axis, placed.row_offset, items, false);
            grid::SizingInput input;
            input.tracks = pass.tracks;
            for (std::size_t i = 0; i < items.size(); ++i)
                input.items.push_back(as_empty ? emptied(row_contribution(items[i], widths[i]))
                                               : row_contribution(items[i], widths[i]));
            for (std::size_t i = 0; i < items.size() && !as_empty; ++i) {
                if (!items[i].element || !subgrids(*items[i].style, false))
                    continue;
                input.items[i] = emptied(input.items[i]);
                LineNames const column_names = inherited_names(columns.lines, placed.column_offset,
                    items[i].area.column_start, items[i].area.column_end - items[i].area.column_start);
                LineNames const row_names = inherited_names(rows.lines, placed.row_offset, items[i].area.row_start,
                    items[i].area.row_end - items[i].area.row_start);
                for (grid::Contribution const& c : subgrid_row_contributions(items[i], widths[i], column_gap, pass.gap,
                         column_sizes, column_positions, column_tracks, list_depth, &column_names, &row_names))
                    input.items.push_back(c);
            }
            input.available = height;
            input.gap = pass.gap;
            input.stretch = style.align_content == css::AlignContent::Stretch;
            pass.sizes = grid::size_tracks(input);
            std::vector<bool> collapsed;
            for (grid::Track const& track : pass.tracks)
                collapsed.push_back(track.collapsed);
            pass.positions = grid::distribute_tracks(pass.sizes, collapsed, pass.gap, height,
                distribution_of(style.align_content), style.align_content_word.safe);
            return pass;
        };
        std::optional<float> row_height = own_height;
        // Size containment down (css-contain-2 §3.2): with no height of its
        // own the container is as tall as its contain-intrinsic-height, or
        // as its rows sized as if it held nothing; the rows are then sized
        // with the items in that height, and what they need past it
        // overflows.
        if (!own_height) {
            if (std::optional<float> const contained = contained_height(style, &container)) {
                row_height = intrinsic_given(style, &container, false, vertical_frame())
                    ? clamp_height(style, *contained)
                    : clamp_height(style, size_rows(std::nullopt, true).positions.extent);
            }
        }
        RowPass row_pass = size_rows(row_height);
        // With no height of its own the rows are sized once against their
        // content, and again against the height that settles: percentages
        // then have something to be of, and a minimum height the content
        // falls short of is room the auto and flexible rows share
        // (css-grid-2 §11.8, §12.7.1).
        if (!row_height) {
            float const settled = clamp_height(style, row_pass.positions.extent);
            // Flexible rows whose factors sum below one take that share of
            // the settled height, as the columns do of the settled width.
            float flex_sum = 0;
            for (grid::Track const& track : row_pass.tracks)
                flex_sum += track.max.kind == grid::Breadth::Kind::Flex ? track.max.value : 0.0f;
            bool const partial_flex = flex_sum > 0 && flex_sum < 1;
            if (rows_use_percentages(style) || partial_flex || settled > row_pass.positions.extent + 0.01f) {
                row_height = settled;
                row_pass = size_rows(row_height);
            }
        }
        // css-grid-2 §12.1 step 3: an item whose contribution to the
        // columns depends on the height it is given — a percentage height
        // (a percentage bound alone keeps its first answer, as browsers
        // do), or lines that run down the page — is asked again at its area's
        // height, and when any answer changed the columns are sized once
        // more, and the rows with them.
        {
            bool changed = false;
            for (std::size_t i = 0; i < items.size(); ++i) {
                GridItem const& item = items[i];
                if (!item.element)
                    continue;
                ComputedStyle const& s = *item.style;
                bool const asks_height = s.height.kind == LengthPercent::Kind::Percent
                    || physical(&s)->writing_mode != frame_mode;
                if (!asks_height || row_rooms[i])
                    continue;
                float const area_height = span_extent(row_pass.sizes, row_pass.positions, row_pass.tracks,
                    item.area.row_start, item.area.row_end).second;
                grid::Contribution const again = column_contribution(item, area_height);
                grid::Contribution const& before = column_input.items[i];
                if (std::abs(again.min_content - before.min_content) > 0.01f
                    || std::abs(again.max_content - before.max_content) > 0.01f) {
                    column_input.items[i] = again;
                    row_rooms[i] = area_height;
                    changed = true;
                }
            }
            if (changed) {
                columns_pass();
                row_pass = size_rows(row_height);
            }
        }

        // Each item in its area. The columns are sized and shared out from
        // the content edge either way; a right-to-left grid then reads
        // them from the other end, so an area's distance from the left
        // becomes the same distance from the right and column one is the
        // rightmost. Everything above this line — track sizing, the
        // placement algorithm, justify-content's share-out — stays as it
        // was, because a mirror leaves all of it true.
        for (std::size_t i = 0; i < items.size(); ++i) {
            GridItem const& item = items[i];
            auto const [x, width]
                = span_extent(column_sizes, column_positions, column_tracks, item.area.column_start, item.area.column_end);
            auto const [y, height]
                = span_extent(row_pass.sizes, row_pass.positions, row_pass.tracks, item.area.row_start, item.area.row_end);
            float const left = rtl ? content_width - x - width : x;
            bool const subgrid = item.element && (subgrids(*item.style, true) || subgrids(*item.style, false));
            if (subgrid && subgrids(*item.style, false)) {
                ComputedStyle const& s = *item.style;
                float const inner_height = std::max(0.0f, height - subgrid_edges(s, false, 0).start
                        - subgrid_edges(s, false, 0).end);
                SubgridAxis& given = subgrid_frames[item.element].rows.emplace(subgrid_tracks_for(item, false, y,
                    row_pass.gap, row_pass.sizes, row_pass.positions, inner_height));
                given.names = inherited_names(rows.lines, placed.row_offset, item.area.row_start,
                    item.area.row_end - item.area.row_start);
            }
            place_grid_item(item, content_x + left, content_y + y, width, height, style, list_depth, fragment,
                automatic_minimum_height(item, row_pass.tracks));
            if (subgrid)
                subgrid_frames.erase(item.element);
        }
        // An absolutely positioned child this container contains is laid
        // out in the area its placement named, not in the padding box.
        if (style.positioned()) {
            give_grid_areas(container, content_x, content_y, content_width, rtl, columns, column_sizes,
                column_positions, column_tracks, placed.column_offset, rows, row_pass.sizes,
                row_pass.positions, row_pass.tracks, placed.row_offset);
        }
        if (row_height)
            return *row_height;
        return row_pass.positions.extent;
    }

    // css-grid-3: grid lanes. Whether the lanes are rows (the items stack
    // across the page) rather than columns (they stack down it): as
    // grid-lanes-direction says, and under normal when only the rows have
    // a template (§2.3).
    static bool lanes_are_rows(ComputedStyle const& style)
    {
        using Axis = css::GridLanesDirection::Axis;
        switch (style.grid_lanes_direction.axis) {
        case Axis::Row: return true;
        case Axis::Column: return false;
        case Axis::Normal: break;
        }
        return !style.grid_template_columns && style.grid_template_rows;
    }

    // The lanes of a grid lanes container and where each item may go in
    // them: the explicit tracks, the implicit ones its definite items and
    // widest span need, and each item's placement in the grid axis.
    struct Lanes {
        bool rows = false;
        AxisTracks axis;
        std::vector<grid::Track> tracks;
        int offset = 0; // the explicit grid's first line
        std::vector<grid::LaneItem> items;
        float gap = 0; // between the lanes
        float stacking_gap = 0; // between the items down a lane
    };

    // `contribution(i)` is what item i asks of the lanes it spans, for the
    // hypothetical sizing that counts an intrinsic auto-repeat.
    Lanes lanes_of(std::vector<GridItem> const& items, ComputedStyle const& style, std::optional<float> lane_size,
        std::optional<float> stacking_size, std::function<grid::Contribution(std::size_t)> const& contribution) const
    {
        Lanes lanes;
        lanes.rows = lanes_are_rows(style);
        css::GridAreas const* const areas = style.grid_template_areas.get();
        css::GridTrackList const* const list
            = (lanes.rows ? style.grid_template_rows : style.grid_template_columns).get();
        auto const* auto_sizes = lanes.rows ? style.grid_auto_rows.get() : style.grid_auto_columns.get();
        lanes.gap = resolve(lanes.rows ? style.row_gap : style.column_gap, lane_size.value_or(0.0f));
        lanes.stacking_gap = resolve(lanes.rows ? style.column_gap : style.row_gap, stacking_size.value_or(0.0f));
        std::optional<float> const max_size = lane_size ? std::nullopt
            : lanes.rows                                ? px_of(style.max_height)
                                                        : px_of(style.max_width);
        std::optional<float> const min_size = lane_size ? std::nullopt
            : lanes.rows                                ? px_of(style.min_height)
                                                        : px_of(style.min_width);
        auto const placement_of = [&](GridItem const& item, grid::AxisLines const& lines) {
            grid::AxisPlacement placement;
            if (item.element) {
                ComputedStyle const& s = *item.style;
                placement = lanes.rows ? grid::resolve_lines(s.grid_row_start, s.grid_row_end, lines)
                                       : grid::resolve_lines(s.grid_column_start, s.grid_column_end, lines);
            }
            placement.span = std::max(1, placement.span);
            if (placement.definite())
                placement.span = std::max(1, placement.end.value_or(*placement.start + placement.span) - *placement.start);
            return placement;
        };

        // §3.1.1: an auto-repeat of intrinsic tracks counts with the sizes a
        // hypothetical pass gives them — every item auto-placed, nothing
        // collapsed, the repetition made often enough for the widest span
        // to land anywhere in it, and each of its tracks as large as the
        // largest of its copies.
        std::vector<float> repeat_sizes;
        bool intrinsic_repeat = false;
        if (list && list->auto_repeat != css::GridTrackList::AutoRepeat::None) {
            for (css::GridTrackList::Track const& track : list->auto_repeat_tracks)
                intrinsic_repeat = intrinsic_repeat || !(track.size.min.is_fixed() || track.size.max.is_fixed());
        }
        if (intrinsic_repeat && (lane_size || max_size || min_size)) {
            auto const k = static_cast<int>(list->auto_repeat_tracks.size());
            int widest = 1;
            for (GridItem const& item : items)
                widest = std::max(widest, placement_of(item, grid::AxisLines {}).span);
            int const copies = std::max(1, 2 + static_cast<int>(std::floor(static_cast<float>(widest - 2) / static_cast<float>(k))));
            AxisTracks const hypothetical = explicit_tracks(list, areas, !lanes.rows, lane_size, max_size, min_size,
                lanes.gap, auto_sizes, nullptr, copies);
            grid::SizingInput input;
            input.tracks = hypothetical.tracks;
            int const count = static_cast<int>(hypothetical.tracks.size());
            for (std::size_t i = 0; i < items.size(); ++i) {
                grid::LaneItem item;
                item.span = std::min(placement_of(items[i], hypothetical.lines).span, count);
                add_lane_contributions(input.items, contribution(i), item, count);
            }
            input.gap = lanes.gap;
            input.stretch = false;
            input.constraint = grid::Constraint::MaxContent;
            std::vector<float> const sizes = grid::size_tracks(input);
            repeat_sizes.assign(static_cast<std::size_t>(k), 0.0f);
            for (std::size_t r = 0; r < hypothetical.repeat_count; ++r) {
                std::size_t const t = hypothetical.repeat_first + r;
                if (t < sizes.size())
                    repeat_sizes[r % static_cast<std::size_t>(k)] = std::max(repeat_sizes[r % static_cast<std::size_t>(k)], sizes[t]);
            }
        }
        lanes.axis = explicit_tracks(list, areas, !lanes.rows, lane_size, max_size, min_size, lanes.gap, auto_sizes,
            repeat_sizes.empty() ? nullptr : &repeat_sizes);

        int const explicit_count = static_cast<int>(lanes.axis.tracks.size());
        std::vector<grid::AxisPlacement> placements;
        int low = 0;
        int high = explicit_count;
        for (GridItem const& item : items) {
            grid::AxisPlacement const placement = placement_of(item, lanes.axis.lines);
            if (placement.definite()) {
                low = std::min(low, *placement.start);
                high = std::max(high, *placement.start + placement.span);
            } else {
                high = std::max(high, placement.span);
            }
            placements.push_back(placement);
        }
        lanes.offset = -low;
        int const count = std::max(1, high - low);
        lanes.tracks = implicit_tracks(lanes.axis, count, lanes.offset, auto_sizes, lane_size);
        int auto_spans = 0;
        for (grid::AxisPlacement const& placement : placements) {
            grid::LaneItem item;
            if (placement.definite()) {
                item.start = *placement.start + lanes.offset;
                item.span = placement.span;
            } else {
                item.span = std::min(placement.span, count);
                auto_spans += item.span;
            }
            lanes.items.push_back(item);
        }
        // §3.3.1 auto-fit: the repetition's tracks a definite item spans are
        // occupied, and so are its first tracks, as many as the auto-placed
        // items' spans add up to (counted over the repetition from its
        // start, occupied or not, as the suite's tests have it); the others
        // collapse.
        if (lanes.axis.fit && lanes.axis.repeat_count > 0) {
            std::vector<bool> occupied(static_cast<std::size_t>(count), false);
            for (grid::LaneItem const& item : lanes.items) {
                if (!item.start)
                    continue;
                for (int t = *item.start; t < *item.start + item.span && t < count; ++t)
                    occupied[static_cast<std::size_t>(t)] = true;
            }
            int left = auto_spans;
            for (std::size_t r = 0; r < lanes.axis.repeat_count; ++r) {
                int const t = lanes.offset + static_cast<int>(lanes.axis.repeat_first + r);
                if (left > 0) {
                    --left;
                    continue;
                }
                if (t < 0 || t >= count || occupied[static_cast<std::size_t>(t)])
                    continue;
                lanes.tracks[static_cast<std::size_t>(t)].collapsed = true;
            }
        }
        return lanes;
    }

    // §3.4: what each item asks of the lanes. A definite item asks it of
    // the lanes it spans; an auto-placed one of every run of lanes it could
    // land in, since it may land in any of them.
    // A run that crosses a collapsed lane is no place an item can land.
    static void add_lane_contributions(std::vector<grid::Contribution>& into, grid::Contribution const& contribution,
        grid::LaneItem const& item, int tracks, std::vector<grid::Track> const* lanes = nullptr)
    {
        if (item.start) {
            grid::Contribution copy = contribution;
            copy.start = *item.start;
            copy.end = *item.start + item.span;
            into.push_back(copy);
            return;
        }
        for (int s = 0; s + item.span <= tracks; ++s) {
            bool closed = false;
            for (int t = s; lanes && t < s + item.span && t < static_cast<int>(lanes->size()); ++t)
                closed = closed || (*lanes)[static_cast<std::size_t>(t)].collapsed;
            if (closed)
                continue;
            grid::Contribution copy = contribution;
            copy.start = s;
            copy.end = s + item.span;
            into.push_back(copy);
        }
    }

    // The tie threshold (§4.2): normal is 1em.
    static float lanes_tolerance(ComputedStyle const& style, std::optional<float> lane_size)
    {
        switch (style.flow_tolerance.kind) {
        case css::FlowTolerance::Kind::Normal: return style.font_size;
        case css::FlowTolerance::Kind::Infinite: return std::numeric_limits<float>::infinity();
        case css::FlowTolerance::Kind::Length: break;
        }
        return std::max(0.0f, resolve(style.flow_tolerance.length, lane_size.value_or(0.0f)));
    }

    static bool lanes_dense(ComputedStyle const& style)
    {
        return style.grid_lanes_dense || style.grid_auto_flow == css::GridAutoFlow::RowDense
            || style.grid_auto_flow == css::GridAutoFlow::ColumnDense;
    }

    // An item's width when it stacks across the page, for its placement:
    // its own, else shrink-to-fit in the container's content box, its
    // containing block along the stacking axis (§4.4.1). Settles
    // content_width; the margin box starts at the item's position.
    void size_lane_item_across(GridItem& item, float containing_width, ComputedStyle const& container,
        std::optional<grid::Constraint> constraint = std::nullopt) const
    {
        item.x_offset = 0;
        item.stretched_width = false;
        if (!item.element) {
            Intrinsic const intrinsic = inline_intrinsic(item.inline_items);
            item.content_width = constraint == grid::Constraint::MinContent ? intrinsic.min
                : constraint == grid::Constraint::MaxContent             ? intrinsic.max
                                                                         : std::min(std::max(intrinsic.min, containing_width), intrinsic.max);
            return;
        }
        ComputedStyle const& s = *item.style;
        float const margins = resolve(s.margin_left, containing_width) + resolve(s.margin_right, containing_width);
        float const edges = resolve(s.padding_left, containing_width) + resolve(s.padding_right, containing_width)
            + s.border_left.width + s.border_right.width;
        if (!s.width.is_auto()) {
            item.content_width = clamp_width(s, as_content_size(s, resolve(s.width, containing_width), edges),
                containing_width, edges);
            return;
        }
        Intrinsic const intrinsic = intrinsic_widths(*item.element, s);
        float const available = std::max(0.0f, containing_width - margins - edges);
        (void)container;
        float const content = constraint == grid::Constraint::MinContent ? intrinsic.min
            : constraint == grid::Constraint::MaxContent             ? intrinsic.max
                                                                     : std::min(std::max(intrinsic.min, available), intrinsic.max);
        item.content_width = clamp_width(s, content, containing_width, edges);
    }

    // An item's outer width across the page once its content width is set.
    static float outer_width(GridItem const& item, float containing_width)
    {
        if (!item.element)
            return item.content_width;
        ComputedStyle const& s = *item.style;
        return item.content_width + resolve(s.margin_left, containing_width) + resolve(s.margin_right, containing_width)
            + resolve(s.padding_left, containing_width) + resolve(s.padding_right, containing_width)
            + s.border_left.width + s.border_right.width;
    }

    // The far end of what the lanes hold along the stacking axis (§5): the
    // furthest running position, less the gap that follows the last item.
    static float stacking_extent(grid::LanesResult const& placed, float gap, bool any)
    {
        if (!any)
            return 0;
        float extent = 0;
        for (float const running : placed.running)
            extent = std::max(extent, running - gap);
        return std::max(0.0f, extent);
    }

    // The stacking axis's content distribution (§6.3): the lanes' contents
    // move as one, and only start, center and end mean anything there.
    static float stacking_offset(grid::Distribution distribution, float free)
    {
        switch (distribution) {
        case grid::Distribution::End: return free;
        case grid::Distribution::Center:
        case grid::Distribution::SpaceAround:
        case grid::Distribution::SpaceEvenly: return free / 2;
        default: return 0;
        }
    }

    float layout_grid_lanes(dom::Element const& container, ComputedStyle const& style, float content_x,
        float content_y, float content_width, Box& fragment, int list_depth,
        std::optional<float> own_height) const
    {
        std::vector<GridItem> items = collect_grid_items(container, style, content_x, content_y, content_width);
        bool const rtl = style.direction == css::Direction::Rtl;
        bool const rows = lanes_are_rows(style);
        std::optional<float> const lane_size = rows ? own_height : std::optional<float>(content_width);
        std::optional<float> const stacking_size = rows ? std::optional<float>(content_width) : own_height;
        // Across the page each item's width comes first, in the content
        // box; its height at that width is what it asks of the rows.
        std::vector<grid::Contribution> contributions;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (rows) {
                size_lane_item_across(items[i], content_width, style);
                items[i].measured_height = grid_item_height(items[i], content_width, list_depth);
                contributions.push_back(row_contribution(items[i], content_width));
            } else {
                contributions.push_back(column_contribution(items[i]));
            }
        }
        Lanes lanes = lanes_of(items, style, lane_size, stacking_size,
            [&](std::size_t i) { return contributions[i]; });
        int const count = static_cast<int>(lanes.tracks.size());
        std::vector<bool> collapsed;
        for (grid::Track const& track : lanes.tracks)
            collapsed.push_back(track.collapsed);

        grid::SizingInput sizing;
        sizing.tracks = lanes.tracks;
        sizing.available = lane_size;
        sizing.gap = lanes.gap;
        // css-grid-3 §3.4.1: a subgrid of the lanes asks nothing itself;
        // its items ask it of the lanes they would span, wherever the
        // subgrid could land.
        auto const lane_subgrid = [&](GridItem const& item) {
            return item.element && subgrids(*item.style, !rows);
        };
        auto const in_lanes = [&](GridItem item, int start, int span) {
            (rows ? item.area.row_start : item.area.column_start) = start;
            (rows ? item.area.row_end : item.area.column_end) = start + span;
            return item;
        };
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (!lane_subgrid(items[i])) {
                add_lane_contributions(sizing.items, contributions[i], lanes.items[i], count, &lanes.tracks);
                continue;
            }
            int const span = std::clamp(lanes.items[i].span, 1, std::max(1, count));
            GridItem const at_zero = in_lanes(items[i], 0, span);
            std::vector<grid::Contribution> const own = rows
                ? subgrid_row_contributions(at_zero, outer_width(items[i], content_width), 0, lanes.gap, {}, {}, {},
                      list_depth)
                : subgrid_column_contributions(at_zero, lanes.gap);
            for (int s = 0; s + span <= count; ++s) {
                if (lanes.items[i].start && *lanes.items[i].start != s)
                    continue;
                for (grid::Contribution c : own) {
                    c.start += s;
                    c.end += s;
                    sizing.items.push_back(c);
                }
            }
        }
        if (rows) {
            sizing.stretch = style.align_content == css::AlignContent::Stretch;
        } else {
            sizing.stretch = style.justify_content == css::JustifyContent::Normal
                || style.justify_content == css::JustifyContent::Stretch;
        }
        std::vector<float> const sizes = grid::size_tracks(sizing);
        grid::TrackPositions const positions = grid::distribute_tracks(sizes, collapsed, lanes.gap, lane_size,
            rows ? distribution_of(style.align_content) : distribution_of(style.justify_content),
            rows ? style.align_content_word.safe : style.justify_content_word.safe);

        grid::LanesInput input;
        input.tracks = count;
        input.items = lanes.items;
        input.track_sizes = sizes;
        input.closed = collapsed;
        input.track_gap = lanes.gap;
        input.gap = lanes.stacking_gap;
        input.tolerance = lanes_tolerance(style, lane_size);
        input.dense = lanes_dense(style);
        input.reverse = style.grid_lanes_direction.track_reverse;
        // An item's size along the stacking axis, once it is in lanes
        // [start, end): down the page its height at the area's width,
        // across it the width it already has.
        std::vector<float> area_sizes(items.size(), 0.0f);
        auto const outer_size = [&](std::size_t i, int start, int end) {
            GridItem& item = items[i];
            float const area = span_extent(sizes, positions, lanes.tracks, start, end).second;
            area_sizes[i] = area;
            if (rows)
                return outer_width(item, content_width);
            size_grid_item_width(item, area, style);
            if (lane_subgrid(item)) {
                float const x = span_extent(sizes, positions, lanes.tracks, start, end).first;
                subgrid_frames[item.element].columns = subgrid_tracks_for(in_lanes(item, start, end - start), true,
                    x + item.x_offset, lanes.gap, sizes, positions, std::max(0.0f, item.content_width));
            }
            item.measured_height = grid_item_height(item, area, list_depth);
            if (lane_subgrid(item))
                subgrid_frames.erase(item.element);
            item.baseline_shift = 0;
            return row_contribution(item, area).min_content;
        };
        grid::LanesResult const placed = grid::place_lanes(input, outer_size);
        float const extent = stacking_extent(placed, lanes.stacking_gap, !items.empty());

        float content_height = own_height.value_or(0.0f);
        if (!own_height)
            content_height = rows ? positions.extent : clamp_height(style, extent);
        float const stacking_room = rows ? content_width : content_height;
        bool const fill_reverse = style.grid_lanes_direction.fill_reverse;
        // The stacked content moves as one (§6.3). The keywords are the
        // axis's own (start is the top, or the inline start across), and
        // normal is the side the stacking starts from. `shift` is from
        // the axis's low coordinate; `flipped` says the stacking runs from
        // the high one.
        bool const axis_reversed = rows && rtl;
        bool const flipped = fill_reverse != axis_reversed;
        float const shift = [&] {
            float const free = stacking_room - extent;
            bool const safe = rows ? style.justify_content_word.safe : style.align_content_word.safe;
            // `safe`: items that overflow start where the stacking does,
            // which is the far end when the fill is reversed.
            grid::Distribution const distribution = safe && free < 0 ? grid::Distribution::Stretch
                : rows                                               ? distribution_of(style.justify_content)
                                                                     : distribution_of(style.align_content);
            float const from_start = distribution == grid::Distribution::Stretch ? (fill_reverse ? free : 0.0f)
                                                                                 : stacking_offset(distribution, free);
            return axis_reversed ? free - from_start : from_start;
        }();
        // An item's margin-box start from the axis's low coordinate, given
        // its distance along the stacking and its size there.
        auto const low_edge = [&](float position, float size) {
            return flipped ? shift + extent - position - size : shift + position;
        };
        // §6.4: an item's alignment container along the stacking axis runs
        // from its margin box's start to the next item in any of its lanes
        // (less the gap before that one), or for the last item of a lane to
        // the end of everything stacked; an item with a neighbor right
        // after it has no room to move.
        std::vector<float> rooms(items.size(), 0.0f);
        {
            std::vector<std::vector<std::size_t>> in_lane(static_cast<std::size_t>(count));
            for (std::size_t i = 0; i < items.size(); ++i) {
                int const first = placed.items[i].start;
                int const last = std::min(count, first + std::max(1, lanes.items[i].span));
                for (int t = std::max(0, first); t < last; ++t)
                    in_lane[static_cast<std::size_t>(t)].push_back(i);
            }
            // The last items' containers reach the content box's far end
            // when that is further than the stacked content.
            float const far_end = std::max(extent, flipped ? shift + extent : stacking_room - shift);
            for (std::size_t i = 0; i < items.size(); ++i) {
                float const from = placed.items[i].position;
                float until = far_end;
                int const first = placed.items[i].start;
                int const last = std::min(count, first + std::max(1, lanes.items[i].span));
                for (int t = std::max(0, first); t < last; ++t) {
                    for (std::size_t const j : in_lane[static_cast<std::size_t>(t)]) {
                        float const next = placed.items[j].position;
                        if (j != i && next > from + 0.01f)
                            until = std::min(until, next - lanes.stacking_gap);
                    }
                }
                rooms[i] = std::max(0.0f, until - from);
            }
        }
        // Column lanes: each item's width in its lane settled first, so that
        // the items of a lane aligned by justify-self: baseline share one.
        if (!rows) {
            std::vector<float> lane_widths(items.size(), 0.0f);
            for (std::size_t i = 0; i < items.size(); ++i) {
                GridItem& item = items[i];
                grid::LanePlacement const& at = placed.items[i];
                int const end = at.start + std::clamp(lanes.items[i].span, 1, std::max(1, count));
                float const lane_extent = span_extent(sizes, positions, lanes.tracks, at.start, end).second;
                if (std::abs(area_sizes[i] - lane_extent) > 0.01f || !item.element) {
                    size_grid_item_width(item, lane_extent, style);
                    item.measured_height = grid_item_height(item, lane_extent, list_depth);
                }
                item.area = { 0, 1, at.start, end };
                lane_widths[i] = lane_extent;
            }
            share_column_baselines(items, lane_widths, style, content_width, list_depth);
        }
        for (std::size_t i = 0; i < items.size(); ++i) {
            GridItem& item = items[i];
            grid::LanePlacement const& at = placed.items[i];
            int const end = at.start + std::clamp(lanes.items[i].span, 1, std::max(1, count));
            auto const [lane_at, lane_extent] = span_extent(sizes, positions, lanes.tracks, at.start, end);
            if (rows) {
                float const outer = outer_width(item, content_width);
                float const room = std::max(rooms[i], outer);
                // Across the page, fill-reverse and right-to-left each
                // stack from the right.
                float const along = low_edge(at.position, room);
                // justify-self within the room: stretch (written) widens an
                // auto width to it; otherwise the width stays and the
                // keyword places it, normal at the start.
                // Only stretch written stretches; normal is the start.
                ComputedStyle const* const s = item.style;
                css::AlignItems const folded_justify
                    = s->justify_self == css::AlignItems::Auto ? style.justify_items : s->justify_self;
                bool const stretch = item.element && s->width.is_auto() && folded_justify == css::AlignItems::Stretch;
                if (item.element) {
                    size_grid_item_width(item, room, style, stretch ? std::nullopt : std::optional<float>(item.content_width));
                    // Normal is the side the stacking starts from.
                    css::AlignItems const folded = s->justify_self == css::AlignItems::Auto ? style.justify_items : s->justify_self;
                    bool const normal = folded == css::AlignItems::Normal || folded == css::AlignItems::Auto;
                    if (normal && !stretch && !s->margin_left.is_auto() && !s->margin_right.is_auto())
                        item.x_offset = flipped ? room - outer : 0.0f;
                }
                item.area = { at.start, end, 0, 1 };
                if (lane_subgrid(item)) {
                    SubgridEdges const edges = subgrid_edges(*item.style, false, 0);
                    subgrid_frames[item.element].rows = subgrid_tracks_for(item, false, lane_at, lanes.gap, sizes,
                        positions, std::max(0.0f, lane_extent - edges.start - edges.end));
                }
                place_grid_item(item, content_x + along, content_y + lane_at, content_width, lane_extent, style,
                    list_depth, fragment);
                if (lane_subgrid(item))
                    subgrid_frames.erase(item.element);
            } else {
                // (Sized in its lane above.)
                item.baseline_shift = 0;
                float const outer = row_contribution(item, lane_extent).min_content;
                float const room = std::max(rooms[i], outer);
                float const down = low_edge(at.position, room);
                float const left = rtl ? content_width - lane_at - lane_extent : lane_at;
                item.area = { 0, 1, at.start, end };
                if (lane_subgrid(item)) {
                    subgrid_frames[item.element].columns = subgrid_tracks_for(item, true, lane_at + item.x_offset,
                        lanes.gap, sizes, positions, std::max(0.0f, item.content_width));
                }
                place_grid_item(item, content_x + left, content_y + down, lane_extent, room, style, list_depth,
                    fragment, std::nullopt, true, fill_reverse);
                if (lane_subgrid(item))
                    subgrid_frames.erase(item.element);
            }
        }
        // §8: an absolutely positioned child this container contains takes
        // its area from the lanes as in a grid; along the stacking axis
        // only lines 1 and 2 (-2 and -1) exist, the stacked content's
        // start and end edges, and any other line is auto.
        if (style.positioned() && !absolute_stack.empty()) {
            float const range_low = shift;
            float const range_high = shift + extent;
            auto const stacking_line = [&](css::GridLine const& line) -> std::optional<float> {
                if (line.kind != css::GridLine::Kind::Line || !line.name.empty())
                    return std::nullopt;
                bool const start_edge = line.number == 1 || line.number == -2;
                if (!start_edge && line.number != 2 && line.number != -1)
                    return std::nullopt;
                return start_edge != flipped ? range_low : range_high;
            };
            bool const lanes_reversed = !rows && rtl;
            for (OutOfFlow& box : absolute_stack.back()) {
                if (!box.element || box_parent(*box.element) != &container)
                    continue;
                ComputedStyle const& s = *box.style;
                css::GridLine const& lane_start = rows ? s.grid_row_start : s.grid_column_start;
                css::GridLine const& lane_end = rows ? s.grid_row_end : s.grid_column_end;
                AbsEdges const across = abspos_edges(lane_start, lane_end, lanes.axis.lines, lanes.offset,
                    sizes.size());
                auto const lane_edge = [&](int line) {
                    float const at = line_position(sizes, positions, lanes.tracks, line);
                    return rows ? content_y + at : content_x + (lanes_reversed ? content_width - at : at);
                };
                if (across.start)
                    (rows ? box.area_top : lanes_reversed ? box.area_right : box.area_left) = lane_edge(*across.start);
                if (across.end)
                    (rows ? box.area_bottom : lanes_reversed ? box.area_left : box.area_right) = lane_edge(*across.end);
                std::optional<float> const from = stacking_line(rows ? s.grid_column_start : s.grid_row_start);
                std::optional<float> const to = stacking_line(rows ? s.grid_column_end : s.grid_row_end);
                float const origin = rows ? content_x : content_y;
                // The edge line 1 names is the box's low side unless the
                // stacking runs the other way.
                if (from) {
                    bool const low = !flipped;
                    (rows ? (low ? box.area_left : box.area_right) : (low ? box.area_top : box.area_bottom))
                        = origin + *from;
                }
                if (to) {
                    bool const low = flipped;
                    (rows ? (low ? box.area_left : box.area_right) : (low ? box.area_top : box.area_bottom))
                        = origin + *to;
                }
            }
        }
        return content_height;
    }

    // A grid lanes container's intrinsic widths: down the page its lanes
    // sized as a grid's columns are; across it, how far the items stack
    // when each is as narrow, or as wide, as its content goes (§5).
    Intrinsic grid_lanes_intrinsic_widths(dom::Element const& container, ComputedStyle const& style) const
    {
        std::vector<GridItem> items = collect_grid_items(container, style, 0, 0, std::nullopt);
        if (contained_width(style, &container))
            items.clear();
        bool const rows = lanes_are_rows(style);
        Lanes lanes = lanes_of(items, style, std::nullopt, std::nullopt, [&](std::size_t i) {
            return rows ? row_contribution(items[i], 0) : column_contribution(items[i]);
        });
        int const count = static_cast<int>(lanes.tracks.size());
        if (lanes.rows) {
            auto const extent = [&](grid::Constraint constraint) {
                grid::LanesInput input;
                input.tracks = count;
                input.items = lanes.items;
                input.track_sizes.assign(static_cast<std::size_t>(count), 0.0f);
                input.gap = lanes.stacking_gap;
                input.tolerance = lanes_tolerance(style, std::nullopt);
                input.dense = lanes_dense(style);
                input.reverse = style.grid_lanes_direction.track_reverse;
                grid::LanesResult const placed = grid::place_lanes(input, [&](std::size_t i, int, int) {
                    size_lane_item_across(items[i], 0, style, constraint);
                    return outer_width(items[i], 0);
                });
                return stacking_extent(placed, lanes.stacking_gap, !items.empty());
            };
            Intrinsic result;
            result.min = extent(grid::Constraint::MinContent);
            result.max = extent(grid::Constraint::MaxContent);
            return result;
        }
        grid::SizingInput input;
        input.tracks = lanes.tracks;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (!items[i].element || !subgrids(*items[i].style, true)) {
                add_lane_contributions(input.items, column_contribution(items[i]), lanes.items[i], count, &lanes.tracks);
                continue;
            }
            // A subgrid's items, wherever it could land (§3.4.1).
            int const span = std::clamp(lanes.items[i].span, 1, std::max(1, count));
            GridItem at_zero = items[i];
            at_zero.area.column_start = 0;
            at_zero.area.column_end = span;
            std::vector<grid::Contribution> const own = subgrid_column_contributions(at_zero, lanes.gap);
            for (int s = 0; s + span <= count; ++s) {
                if (lanes.items[i].start && *lanes.items[i].start != s)
                    continue;
                for (grid::Contribution c : own) {
                    c.start += s;
                    c.end += s;
                    input.items.push_back(c);
                }
            }
        }
        input.gap = lanes.gap;
        input.stretch = false;
        auto const total = [&](grid::Constraint constraint) {
            input.constraint = constraint;
            std::vector<float> const sizes = grid::size_tracks(input);
            float sum = 0;
            int used = 0;
            for (std::size_t t = 0; t < sizes.size(); ++t) {
                if (lanes.tracks[t].collapsed)
                    continue;
                sum += sizes[t];
                ++used;
            }
            return sum + (used > 1 ? lanes.gap * static_cast<float>(used - 1) : 0.0f);
        };
        Intrinsic result;
        result.min = total(grid::Constraint::MinContent);
        result.max = total(grid::Constraint::MaxContent);
        return result;
    }

    // A grid container's intrinsic widths: its columns sized under a
    // min-content, then a max-content constraint, gaps included.
    // A contribution that asks for nothing, for an item of a grid sized as
    // if empty: it keeps its place among the tracks.
    static grid::Contribution emptied(grid::Contribution contribution)
    {
        contribution.minimum = 0;
        contribution.min_content = 0;
        contribution.max_content = 0;
        return contribution;
    }

    Intrinsic grid_intrinsic_widths(dom::Element const& container, ComputedStyle const& style) const
    {
        if (style.grid_lanes)
            return grid_lanes_intrinsic_widths(container, style);
        std::vector<GridItem> items = collect_grid_items(container, style, 0, 0, std::nullopt);
        // Under size containment across, the tracks are sized as if the
        // grid were empty.
        if (contained_width(style, &container))
            items.clear();
        float const column_gap = resolve(style.column_gap, 0);
        css::GridAreas const* const areas = style.grid_template_areas.get();
        AxisTracks const columns = explicit_tracks(style.grid_template_columns.get(), areas, true, std::nullopt,
            px_of(style.max_width), px_of(style.min_width), column_gap, style.grid_auto_columns.get());
        AxisTracks const rows = explicit_tracks(style.grid_template_rows.get(), areas, false, std::nullopt,
            px_of(style.max_height), px_of(style.min_height), 0, style.grid_auto_rows.get());
        grid::PlacedGrid const placed = place_grid(items, columns, rows, style.grid_auto_flow);
        std::vector<grid::Track> column_tracks = implicit_tracks(columns, placed.columns, placed.column_offset,
            style.grid_auto_columns.get(), std::nullopt);
        collapse_empty(column_tracks, columns, placed.column_offset, items, true);
        std::vector<grid::Track> const fixed_rows = implicit_tracks(rows, placed.rows, placed.row_offset,
            style.grid_auto_rows.get(), std::nullopt);
        float const row_gap = resolve(style.row_gap, 0);
        grid::SizingInput input;
        input.tracks = column_tracks;
        for (GridItem const& item : items) {
            if (item.element && subgrids(*item.style, true)) {
                input.items.push_back(emptied(column_contribution(item)));
                LineNames const names = inherited_names(columns.lines, placed.column_offset, item.area.column_start,
                    item.area.column_end - item.area.column_start);
                for (grid::Contribution const& c : subgrid_column_contributions(item, column_gap, &names))
                    input.items.push_back(c);
                continue;
            }
            input.items.push_back(column_contribution(item, fixed_row_room(item, fixed_rows, row_gap)));
        }
        input.gap = column_gap;
        input.stretch = false;
        auto const total = [&](grid::Constraint constraint) {
            input.constraint = constraint;
            std::vector<float> const sizes = grid::size_tracks(input);
            float sum = 0;
            int count = 0;
            for (std::size_t t = 0; t < sizes.size(); ++t) {
                if (column_tracks[t].collapsed)
                    continue;
                sum += sizes[t];
                ++count;
            }
            return sum + (count > 1 ? column_gap * static_cast<float>(count - 1) : 0.0f);
        };
        Intrinsic result;
        result.min = total(grid::Constraint::MinContent);
        result.max = total(grid::Constraint::MaxContent);
        return result;
    }

    // The flexbox algorithm in one pass: the items, their base sizes, the
    // lines, flexible lengths, cross sizes and alignment, then placement.
    // Returns the content height.
    float layout_flex(dom::Element const& container, ComputedStyle const& style, float content_x,
        float content_y, float content_width, Box& fragment, int list_depth,
        std::optional<float> own_height = std::nullopt) const
    {
        using css::AlignContent;
        using css::AlignItems;
        using css::FlexDirection;
        using css::JustifyContent;
        bool const horizontal = style.flex_direction == FlexDirection::Row
            || style.flex_direction == FlexDirection::RowReverse;
        bool const wrap = style.flex_wrap != css::FlexWrap::NoWrap;
        bool const rtl = style.direction == css::Direction::Rtl;
        // Both axes are laid out from the low coordinate and the ends are
        // swapped by walking backwards, so each axis needs one answer:
        // does it run the other way? A row's main axis is the inline axis,
        // so `direction` reverses it as `row-reverse` does — and the two
        // together cancel. A column's main axis runs down whichever way
        // the text reads, and it is that column's CROSS axis that is the
        // inline one. `wrap-reverse` swaps the cross ends on top of that
        // (css-flexbox-1 §5.3), which is what makes align-items: flex-start
        // the far side.
        bool const main_reversed = (style.flex_direction == FlexDirection::RowReverse
                                       || style.flex_direction == FlexDirection::ColumnReverse)
            != (horizontal && rtl);
        bool const cross_reversed = (style.flex_wrap == css::FlexWrap::WrapReverse)
            != (!horizontal && rtl);
        // The inner sizes: the width is definite here, the height when
        // written as a length, a percentage of a definite containing
        // height, or settled by the container's own formatting context.
        std::optional<float> const definite_height = own_height;
        std::optional<float> const main_size
            = horizontal ? std::optional<float>(content_width) : definite_height;
        std::optional<float> const cross_size
            = horizontal ? definite_height : std::optional<float>(content_width);
        // A percentage gap is of the container's content box in that axis,
        // zero while the height is indefinite.
        float const column_gap = resolve(style.column_gap, content_width);
        float const row_gap = resolve(style.row_gap, definite_height.value_or(0.0f));
        float const main_gap = horizontal ? column_gap : row_gap;
        float const cross_gap = horizontal ? row_gap : column_gap;

        // 1. The items: element children in order, and the container's own
        // text wrapped in anonymous items; a ::before or ::after box is an
        // item at its end with its own style and its text as content.
        std::vector<FlexItem> items;
        std::vector<InlineItem> pending;
        auto const flush_text = [&] {
            bool content = false;
            for (InlineItem const& item : pending) {
                if (is_inline_content(item))
                    content = true;
            }
            if (content) {
                FlexItem item;
                item.style = &style;
                item.inline_items = std::move(pending);
                items.push_back(std::move(item));
            }
            pending.clear();
        };
        auto const add_generated = [&](css::GeneratedBox const& box, dom::Element const& owner) {
            if (is_contents(box.style)) {
                // No item of its own: its text joins the text around it.
                append_generated(box, owner, pending);
                return;
            }
            if (box.style.out_of_flow()) {
                // Out of the flow, as an element child is: no item, placed
                // against the container once it is done.
                flush_text();
                bool const static_rtl = style.direction == css::Direction::Rtl;
                record_out_of_flow(owner, box.style,
                    std::make_pair(static_rtl ? content_x + content_width : content_x, content_y), static_rtl);
                return;
            }
            flush_text();
            FlexItem item;
            item.element = &owner;
            item.style = &box.style;
            item.generated = &box;
            item.order = box.style.order;
            item.grow = box.style.flex_grow;
            item.shrink = box.style.flex_shrink;
            std::u32string const text = decode_utf8(box.text);
            if (!text.empty())
                append_text(text, &box.style, item.inline_items, &owner);
            items.push_back(std::move(item));
        };
        // The container's children, and a display: contents child's
        // generated boxes and children where it stands (CSS Display 3 §2.5).
        std::function<void(dom::Element const&, ComputedStyle const&)> children_of;
        children_of = [&](dom::Element const& parent, ComputedStyle const& parent_style) {
        if (css::GeneratedBox const* const before = before_of(&parent_style))
            add_generated(*before, parent);
        for (dom::Node const* child : dom::flat_children(parent)) {
            if (hidden_by_details(*child))
                continue;
            if (child->is_text()) {
                std::u32string const text = decode_utf8(static_cast<dom::Text const*>(child)->data);
                if (!text.empty())
                    append_text(text, &parent_style, pending, &parent);
                continue;
            }
            if (!child->is_element())
                continue;
            auto const& element = static_cast<dom::Element const&>(*child);
            ComputedStyle const* child_style = style_of(element);
            if (!child_style || child_style->display == Display::None)
                continue;
            if (is_contents(*child_style)) {
                children_of(element, *child_style);
                continue;
            }
            if (child_style->out_of_flow()) {
                // Not an item: placed against the container once it is done.
                // It still stands between the text before it and the text
                // after, which make two anonymous items, not one (a child
                // that is display: none, above, parts nothing).
                flush_text();
                bool const static_rtl = style.direction == css::Direction::Rtl;
                record_out_of_flow(element, *child_style,
                    std::make_pair(static_rtl ? content_x + content_width : content_x, content_y),
                    static_rtl);
                continue;
            }
            flush_text();
            FlexItem item;
            item.element = &element;
            item.style = child_style;
            item.order = child_style->order;
            item.grow = child_style->flex_grow;
            item.shrink = child_style->flex_shrink;
            items.push_back(std::move(item));
        }
        if (css::GeneratedBox const* const after = after_of(&parent_style))
            add_generated(*after, parent);
        };
        children_of(container, style);
        flush_text();
        if (items.empty())
            return definite_height.value_or(0.0f);
        std::stable_sort(items.begin(), items.end(),
            [](FlexItem const& a, FlexItem const& b) { return a.order < b.order; });

        // 2. Each item's edges, flex base size and automatic minimum.
        for (FlexItem& item : items) {
            ComputedStyle const& s = *item.style;
            bool const anonymous = !item.element;
            float const margin_left = anonymous ? 0 : resolve(s.margin_left, content_width);
            float const margin_right = anonymous ? 0 : resolve(s.margin_right, content_width);
            float const margin_top = anonymous ? 0 : resolve(s.margin_top, content_width);
            float const margin_bottom = anonymous ? 0 : resolve(s.margin_bottom, content_width);
            float const horizontal_edges = anonymous ? 0
                : resolve(s.padding_left, content_width) + resolve(s.padding_right, content_width)
                    + s.border_left.width + s.border_right.width;
            float const vertical_edges = anonymous ? 0
                : resolve(s.padding_top, content_width) + resolve(s.padding_bottom, content_width)
                    + s.border_top.width + s.border_bottom.width;
            bool const auto_left = !anonymous && s.margin_left.is_auto();
            bool const auto_right = !anonymous && s.margin_right.is_auto();
            bool const auto_top = !anonymous && s.margin_top.is_auto();
            bool const auto_bottom = !anonymous && s.margin_bottom.is_auto();
            bool const scroll_container = !anonymous && s.overflow_applies
                && (css::scrolls(s.overflow_x) || css::scrolls(s.overflow_y));
            if (horizontal) {
                item.margin_start = margin_left;
                item.margin_end = margin_right;
                item.margin_cross_start = margin_top;
                item.margin_cross_end = margin_bottom;
                item.auto_start = auto_left;
                item.auto_end = auto_right;
                item.auto_cross_start = auto_top;
                item.auto_cross_end = auto_bottom;
                item.edges_main = horizontal_edges;
                item.edges_cross = vertical_edges;
            } else {
                item.margin_start = margin_top;
                item.margin_end = margin_bottom;
                item.margin_cross_start = margin_left;
                item.margin_cross_end = margin_right;
                item.auto_start = auto_top;
                item.auto_end = auto_bottom;
                item.auto_cross_start = auto_left;
                item.auto_cross_end = auto_right;
                item.edges_main = vertical_edges;
                item.edges_cross = horizontal_edges;
            }

            // The flex base size: flex-basis, else the main size property,
            // else the content's size.
            LengthPercent basis = anonymous ? LengthPercent::auto_value() : s.flex_basis;
            // Only a basis that is really `auto` defers to the main size
            // property: a content keyword is a basis of its own.
            if (basis.is_auto() && !basis.is_content_size() && !anonymous)
                basis = horizontal ? s.width : s.height;
            bool const definite_basis = !basis.is_auto()
                && (basis.kind == LengthPercent::Kind::Px || main_size.has_value());
            Intrinsic const intrinsic = anonymous || item.generated
                ? inline_intrinsic(item.inline_items)
                : intrinsic_widths(*item.element, s);
            if (horizontal) {
                // A written base, minimum or maximum names the border box
                // under border-box; the item's sizes here are content sizes.
                auto const content = [&](float written, float edges) {
                    return anonymous ? written : as_content_size(s, written, edges);
                };
                // The room a fit-content basis or bound would fit into: what
                // the line offers along the main axis, less this item's own
                // margins and edges. With no definite main size there is no
                // room to fit into and it reads as the content's widest.
                float const available_main = main_size
                    ? std::max(0.0f,
                          *main_size - item.margin_start - item.margin_end - item.edges_main)
                    : intrinsic.max;
                item.base = definite_basis
                    ? content(resolve(basis, main_size.value_or(0)), item.edges_main)
                    : intrinsic.max;
                if (!definite_basis && basis.is_content_size())
                    item.base = content_size_of(basis, intrinsic.min, intrinsic.max, available_main);
                // The minimum: min-width as written, else the automatic one —
                // the content's narrowest, no more than a written width or a
                // maximum. A scroll container has no automatic minimum (css-flexbox-1
                // §4.5): what it holds may be cut off.
                if (!anonymous && s.min_width.is_content_size()) {
                    item.minimum
                        = content_size_of(s.min_width, intrinsic.min, intrinsic.max, available_main);
                } else if (!anonymous && !s.min_width.is_auto()) {
                    item.minimum = content(resolve(s.min_width, content_width), item.edges_main);
                } else {
                    item.minimum = scroll_container ? 0.0f : intrinsic.min;
                    if (!anonymous && s.width.is_content_size())
                        item.minimum = std::min(item.minimum,
                            content_size_of(s.width, intrinsic.min, intrinsic.max, available_main));
                    else if (!anonymous && !s.width.is_auto())
                        item.minimum = std::min(item.minimum,
                            content(resolve(s.width, content_width), item.edges_main));
                }
                if (!anonymous && s.max_width.is_content_size()) {
                    item.maximum
                        = content_size_of(s.max_width, intrinsic.min, intrinsic.max, available_main);
                    item.minimum = std::min(item.minimum, *item.maximum);
                } else if (!anonymous && !s.max_width.is_auto()) {
                    item.maximum = content(resolve(s.max_width, content_width), item.edges_main);
                    item.minimum = std::min(item.minimum, *item.maximum);
                }
                std::optional<float> const written_cross
                    = anonymous ? std::nullopt : definite_height_of(s, cross_size, item.edges_cross);
                item.cross_is_auto = !written_cross;
                if (written_cross)
                    item.cross = clamp_height(s, *written_cross, cross_size, item.edges_cross);
            } else {
                // A column's cross size is the width — stretched to the line,
                // as written, or shrink-to-fit — and the base is the height at
                // that width.
                float const available = std::max(0.0f,
                    content_width - item.margin_cross_start - item.margin_cross_end - item.edges_cross);
                auto const content = [&](float written, float edges) {
                    return anonymous ? written : as_content_size(s, written, edges);
                };
                if (!anonymous && s.width.is_content_size()) {
                    item.cross = content_size_of(s.width, intrinsic.min, intrinsic.max, available);
                    item.cross_is_auto = false;
                } else if (!anonymous && !s.width.is_auto()) {
                    item.cross = content(resolve(s.width, content_width), item.edges_cross);
                    item.cross_is_auto = false;
                } else {
                    bool const stretch = item_alignment(item, style) == AlignItems::Stretch;
                    item.cross = stretch ? available
                                         : std::min(std::max(intrinsic.min, available), intrinsic.max);
                    item.cross_is_auto = true;
                }
                if (!anonymous)
                    item.cross = clamp_width(s, item.cross, content_width, item.edges_cross);
                float const content_height
                    = measure_item_height(item, item.cross, content_width, list_depth);
                item.base = definite_basis
                    ? content(resolve(basis, main_size.value_or(0)), item.edges_main)
                    : content_height;
                if (!anonymous && s.min_height.kind == LengthPercent::Kind::Px)
                    item.minimum = content(s.min_height.value, item.edges_main);
                else
                    item.minimum = std::min(content_height, item.base);
                if (!anonymous && s.max_height.kind == LengthPercent::Kind::Px) {
                    item.maximum = content(s.max_height.value, item.edges_main);
                    item.minimum = std::min(item.minimum, *item.maximum);
                }
            }
            item.base = std::max(0.0f, item.base);
            item.hypothetical = std::max(item.base, item.minimum);
            if (item.maximum)
                item.hypothetical = std::min(item.hypothetical, *item.maximum);
        }

        // 3. Lines: everything on one, or as many as fit when wrapping.
        std::vector<std::vector<std::size_t>> lines;
        {
            std::vector<std::size_t> line;
            float used = 0;
            for (std::size_t i = 0; i < items.size(); ++i) {
                FlexItem const& item = items[i];
                float const outer
                    = item.margin_start + item.edges_main + item.hypothetical + item.margin_end;
                if (wrap && main_size && !line.empty() && used + main_gap + outer > *main_size + 0.01f) {
                    lines.push_back(std::move(line));
                    line.clear();
                    used = 0;
                }
                used += (line.empty() ? 0 : main_gap) + outer;
                line.push_back(i);
            }
            lines.push_back(std::move(line));
        }

        // 4. Flexible lengths: items grow into a line's free space or shrink
        // out of its overflow, each weighted by its factor (and its base
        // size when shrinking), never below its minimum — one that hits its
        // minimum is frozen there and the rest share what remains.
        for (std::vector<std::size_t> const& line : lines) {
            for (std::size_t const i : line) {
                items[i].main = items[i].hypothetical;
                items[i].frozen = false;
            }
            if (!main_size)
                continue;
            float const available = *main_size - main_gap * static_cast<float>(line.size() - 1);
            float sum_hypothetical = 0;
            for (std::size_t const i : line) {
                FlexItem const& item = items[i];
                sum_hypothetical
                    += item.margin_start + item.edges_main + item.hypothetical + item.margin_end;
            }
            bool const growing = sum_hypothetical < available;
            for (std::size_t const i : line) {
                FlexItem& item = items[i];
                float const factor = growing ? item.grow : item.shrink;
                if (factor <= 0 || (!growing && item.base < item.hypothetical))
                    item.frozen = true;
            }
            for (int round = 0; round < 64; ++round) {
                float free = available;
                float sum_factor = 0;
                float sum_scaled = 0;
                std::size_t open = 0;
                for (std::size_t const i : line) {
                    FlexItem const& item = items[i];
                    if (item.frozen) {
                        free -= item.outer_main();
                    } else {
                        free -= item.margin_start + item.edges_main + item.base + item.margin_end;
                        sum_factor += growing ? item.grow : item.shrink;
                        sum_scaled += item.shrink * item.base;
                        ++open;
                    }
                }
                if (open == 0)
                    break;
                std::vector<std::size_t> clamped;
                for (std::size_t const i : line) {
                    FlexItem& item = items[i];
                    if (item.frozen)
                        continue;
                    float target = item.base;
                    if (growing && free > 0 && sum_factor > 0)
                        target = item.base + free * item.grow / sum_factor;
                    else if (!growing && free < 0 && sum_scaled > 0)
                        target = item.base + free * (item.shrink * item.base) / sum_scaled;
                    float size = std::max(target, item.minimum);
                    if (item.maximum)
                        size = std::min(size, *item.maximum);
                    if (size > target + 0.001f || size < target - 0.001f)
                        clamped.push_back(i);
                    item.main = size;
                }
                if (clamped.empty())
                    break;
                for (std::size_t const i : clamped)
                    items[i].frozen = true;
            }
        }

        // 5. Cross sizes: each item's, then each line's.
        for (FlexItem& item : items) {
            if (horizontal && item.cross_is_auto)
                item.cross = measure_item_height(item, item.main, content_width, list_depth);
        }
        std::vector<float> line_cross(lines.size(), 0.0f);
        for (std::size_t l = 0; l < lines.size(); ++l) {
            for (std::size_t const i : lines[l])
                line_cross[l] = std::max(line_cross[l], items[i].outer_cross());
        }
        // Baseline alignment (css-flexbox-1 §8.3, §9.4 step 8): the items of
        // a line aligned by baseline share one, the line as tall as the
        // furthest any of them reaches above it plus the furthest below. An
        // item takes part when its lines run along the main axis — a row's
        // horizontal items, a column's vertical ones; one that makes no line
        // has a baseline synthesized at its border box's line-under edge.
        // Across the page, items whose lines stack leftwards share from the
        // line's right edge, apart from those stacking rightwards (§9.2).
        // Auto margins across the line keep an item out of it.
        for (std::size_t l = 0; l < lines.size(); ++l) {
            struct Member {
                std::size_t index;
                float from_start; // margin-box cross-start edge to the baseline
            };
            std::vector<Member> groups[2];
            for (std::size_t const i : lines[l]) {
                FlexItem& item = items[i];
                item.baseline_shares = false;
                if (item_alignment(item, style) != css::AlignItems::Baseline || item.auto_cross_start
                    || item.auto_cross_end || item.generated)
                    continue;
                if (item.element && item.style->align_self != css::AlignItems::Auto && item.style->align_self_word.last)
                    continue;
                css::WritingMode const mode = item.element ? physical(item.style)->writing_mode : frame_mode;
                bool const contained = item.element && (item.style->used_contain() & ComputedStyle::contain_layout) != 0;
                if (horizontal) {
                    if (css::is_vertical(mode) != css::is_vertical(frame_mode))
                        continue;
                    std::optional<float> baseline;
                    if (!contained)
                        baseline = measure_item_baseline(item.element, *item.style, item.inline_items, item.main,
                            content_width, list_depth);
                    groups[0].push_back({ i, item.margin_cross_start
                            + item_alignment_baseline(baseline, *item.style, style, item.edges_cross + item.cross) });
                } else {
                    if (frame_mode != css::WritingMode::HorizontalTb || !css::is_vertical(mode) || !item.element)
                        continue;
                    bool const stack_left = css::blocks_run_left(mode);
                    std::optional<float> baseline_x;
                    if (!contained)
                        baseline_x = measure_item_vertical_baseline(*item.element, *item.style, item.cross,
                            content_width, list_depth, stack_left);
                    // Synthesized at the left border edge, the line-under
                    // side of a vertical box.
                    float const at = baseline_x.value_or(item.margin_cross_start);
                    groups[stack_left ? 1 : 0].push_back({ i, stack_left ? item.outer_cross() - at : at });
                }
            }
            for (int g = 0; g < 2; ++g) {
                if (groups[g].empty())
                    continue;
                // The largest distance each way, either of which may be
                // negative: a baseline outside its own item (§9.4 step 8).
                float above = groups[g].front().from_start;
                float below = items[groups[g].front().index].outer_cross() - above;
                for (Member const& member : groups[g]) {
                    above = std::max(above, member.from_start);
                    below = std::max(below, items[member.index].outer_cross() - member.from_start);
                }
                line_cross[l] = std::max(line_cross[l], above + below);
                for (Member const& member : groups[g]) {
                    FlexItem& item = items[member.index];
                    item.baseline_shares = true;
                    item.baseline_from_end = g == 1;
                    item.baseline_shift = above - member.from_start;
                }
            }
        }
        // A single-line container (flex-wrap: nowrap) with a definite cross
        // size gives its one line that size; a wrapping container whose
        // items happened to fit one line keeps that line its items' size.
        if (!wrap && cross_size)
            line_cross[0] = *cross_size;
        // One of no definite height holds its line within its own minimum
        // and maximum (css-flexbox-1 §9.4 step 8), and what stretches across
        // the line stops where the container does.
        else if (!wrap && horizontal)
            line_cross[0] = clamp_height(style, line_cross[0]);

        // 6. The lines across the container: align-content shares the free
        // cross space among them.
        float cross_cursor = 0;
        float line_gap = cross_gap;
        {
            float total = cross_gap * static_cast<float>(lines.size() - 1);
            for (float const size : line_cross)
                total += size;
            float const free = cross_size ? *cross_size - total : 0.0f;
            auto const n = static_cast<float>(lines.size());
            AlignContent align = style.align_content;
            // The lines are laid out from the low coordinate either way, so
            // a backwards cross axis packs them against the other end.
            // start and end (and a baseline, which falls back to them)
            // name the writing mode's ends, which wrap-reverse leaves
            // where they were (css-align-3 §4.1).
            bool const cross_start_high = cross_reversed != (style.flex_wrap == css::FlexWrap::WrapReverse);
            css::AlignmentWord const& lines_word = style.align_content_word;
            if (lines_word.keyword == css::AlignmentKeyword::Start || lines_word.keyword == css::AlignmentKeyword::End
                || lines_word.keyword == css::AlignmentKeyword::Baseline) {
                bool const at_end = lines_word.keyword == css::AlignmentKeyword::End || lines_word.last;
                align = at_end != cross_start_high ? AlignContent::FlexEnd : AlignContent::FlexStart;
            } else if (cross_reversed) {
                if (align == AlignContent::FlexStart)
                    align = AlignContent::FlexEnd;
                else if (align == AlignContent::FlexEnd)
                    align = AlignContent::FlexStart;
            }
            // `safe`: lines that overflow start at the start (§4.4).
            if (free < 0 && lines_word.safe)
                align = cross_start_high ? AlignContent::FlexEnd : AlignContent::FlexStart;
            if (free < 0
                && (align == AlignContent::SpaceBetween || align == AlignContent::SpaceAround
                    || align == AlignContent::SpaceEvenly))
                align = cross_reversed ? AlignContent::FlexEnd : AlignContent::FlexStart;
            switch (align) {
            case AlignContent::Stretch:
                if (free > 0) {
                    for (float& size : line_cross)
                        size += free / n;
                }
                break;
            case AlignContent::FlexStart:
                break;
            case AlignContent::FlexEnd:
                cross_cursor = free;
                break;
            case AlignContent::Center:
                cross_cursor = free / 2;
                break;
            case AlignContent::SpaceBetween:
                if (lines.size() > 1)
                    line_gap += free / (n - 1);
                break;
            case AlignContent::SpaceAround:
                cross_cursor = free / (2 * n);
                line_gap += free / n;
                break;
            case AlignContent::SpaceEvenly:
                cross_cursor = free / (n + 1);
                line_gap += free / (n + 1);
                break;
            }
        }

        // 7. Placement: each line's items along the main axis as
        // justify-content says, each item across its line as its alignment says.
        float extent_main = 0; // what the items take along an indefinite main axis
        for (std::size_t step = 0; step < lines.size(); ++step) {
            std::size_t const l = cross_reversed ? lines.size() - 1 - step : step;
            std::vector<std::size_t> const& line = lines[l];
            float const height_of_line = line_cross[l];
            auto const n = static_cast<float>(line.size());
            float used = main_gap * (n - 1);
            for (std::size_t const i : line)
                used += items[i].outer_main();
            extent_main = std::max(extent_main, used);
            float free = main_size ? *main_size - used : 0.0f;
            // An auto margin along the main axis takes the room the line
            // has left over, shared equally among however many say auto,
            // and justify-content then has nothing left to share out.
            if (free > 0) {
                int autos = 0;
                for (std::size_t const i : line)
                    autos += (items[i].auto_start ? 1 : 0) + (items[i].auto_end ? 1 : 0);
                if (autos > 0) {
                    float const share = free / static_cast<float>(autos);
                    for (std::size_t const i : line) {
                        if (items[i].auto_start)
                            items[i].margin_start += share;
                        if (items[i].auto_end)
                            items[i].margin_end += share;
                    }
                    free = 0;
                }
            }
            JustifyContent justify = style.justify_content;
            // normal and stretch are flex-start on a flex line.
            if (justify == JustifyContent::Normal || justify == JustifyContent::Stretch)
                justify = JustifyContent::FlexStart;
            // start and end name the writing mode's ends, which a -reverse
            // direction leaves where they were; left and right the line's
            // own, along a row, and the start along a column (§4.1).
            bool const direction_reversed = style.flex_direction == FlexDirection::RowReverse
                || style.flex_direction == FlexDirection::ColumnReverse;
            bool const main_start_high = main_reversed != direction_reversed;
            css::AlignmentWord const& items_word = style.justify_content_word;
            using Word = css::AlignmentKeyword;
            if (items_word.keyword == Word::Start || items_word.keyword == Word::End || items_word.keyword == Word::Left
                || items_word.keyword == Word::Right) {
                bool high = (items_word.keyword == Word::End) != main_start_high;
                if (items_word.keyword == Word::Left || items_word.keyword == Word::Right)
                    high = horizontal ? items_word.keyword == Word::Right : main_start_high;
                justify = high ? JustifyContent::FlexEnd : JustifyContent::FlexStart;
            } else if (main_reversed) {
                if (justify == JustifyContent::FlexStart)
                    justify = JustifyContent::FlexEnd;
                else if (justify == JustifyContent::FlexEnd)
                    justify = JustifyContent::FlexStart;
            }
            if (free < 0 && items_word.safe)
                justify = main_start_high ? JustifyContent::FlexEnd : JustifyContent::FlexStart;
            if (free < 0
                && (justify == JustifyContent::SpaceBetween || justify == JustifyContent::SpaceAround
                    || justify == JustifyContent::SpaceEvenly))
                justify = main_reversed ? JustifyContent::FlexEnd : JustifyContent::FlexStart;
            float main_cursor = 0;
            float between = main_gap;
            switch (justify) {
            case JustifyContent::Normal:
            case JustifyContent::Stretch:
            case JustifyContent::FlexStart:
                break;
            case JustifyContent::FlexEnd:
                main_cursor = free;
                break;
            case JustifyContent::Center:
                main_cursor = free / 2;
                break;
            case JustifyContent::SpaceBetween:
                if (line.size() > 1)
                    between += free / (n - 1);
                break;
            case JustifyContent::SpaceAround:
                main_cursor = free / (2 * n);
                between += free / n;
                break;
            case JustifyContent::SpaceEvenly:
                main_cursor = free / (n + 1);
                between += free / (n + 1);
                break;
            }
            for (std::size_t k = 0; k < line.size(); ++k) {
                FlexItem& item = items[main_reversed ? line[line.size() - 1 - k] : line[k]];
                float cross_pos = 0;
                // Across the line an auto margin takes the leftover too,
                // and the item's alignment is not consulted at all.
                if (item.auto_cross_start || item.auto_cross_end) {
                    float const spare = std::max(0.0f, height_of_line - item.outer_cross());
                    if (item.auto_cross_start && item.auto_cross_end)
                        cross_pos = spare / 2;
                    else if (item.auto_cross_start)
                        cross_pos = spare;
                    float const x_at = horizontal ? content_x + main_cursor
                                                  : content_x + cross_cursor + cross_pos;
                    float const y_at = horizontal ? content_y + cross_cursor + cross_pos
                                                  : content_y + main_cursor;
                    place_flex_item(item, horizontal, x_at, y_at, content_width, list_depth,
                        fragment, style.direction == css::Direction::Rtl);
                    main_cursor += item.outer_main() + between;
                    continue;
                }
                AlignItems alignment = item_alignment(item, style);
                // An item with a cross size of its own has nothing to
                // stretch, so it stands at the cross start like any other.
                if (alignment == AlignItems::Stretch && !item.cross_is_auto)
                    alignment = AlignItems::FlexStart;
                // The line is filled from its low edge, so an item asking
                // for the cross start of a backwards axis sits at the far
                // side of its line, and one asking for the end at the near.
                // Baseline is not swapped: the group keeps the side its
                // items' lines put it on, whichever way the lines wrap.
                if (cross_reversed) {
                    if (alignment == AlignItems::FlexStart)
                        alignment = AlignItems::FlexEnd;
                    else if (alignment == AlignItems::FlexEnd)
                        alignment = AlignItems::FlexStart;
                }
                // start and end name the writing mode's ends, which
                // wrap-reverse leaves where they were, and self-start and
                // self-end the item's own (css-align-3 §4.1). `safe` gives
                // an item that does not fit its line the start (§4.4).
                {
                    css::AlignmentWord const& self_word
                        = item.element && item.style->align_self_word.keyword != Word::Auto ? item.style->align_self_word
                                                                                             : style.align_items_word;
                    bool const cross_start_high = cross_reversed != (style.flex_wrap == css::FlexWrap::WrapReverse);
                    auto const at = [&](bool high) { alignment = high ? AlignItems::FlexEnd : AlignItems::FlexStart; };
                    if (alignment == AlignItems::FlexStart || alignment == AlignItems::FlexEnd) {
                        if (self_word.keyword == Word::Start || self_word.keyword == Word::End)
                            at((self_word.keyword == Word::End) != cross_start_high);
                        else if (self_word.keyword == Word::SelfStart || self_word.keyword == Word::SelfEnd)
                            at((self_word.keyword == Word::SelfEnd) != own_start_high(*item.style, !horizontal));
                    }
                    if (self_word.safe && height_of_line < item.outer_cross() && alignment != AlignItems::Stretch)
                        at(cross_start_high);
                }
                switch (alignment) {
                case AlignItems::Stretch:
                    if (item.cross_is_auto)
                        item.cross = std::max(0.0f,
                            height_of_line - item.margin_cross_start - item.margin_cross_end
                                - item.edges_cross);
                    break;
                case AlignItems::FlexEnd:
                    cross_pos = height_of_line - item.outer_cross();
                    break;
                case AlignItems::Center:
                    cross_pos = (height_of_line - item.outer_cross()) / 2;
                    break;
                case AlignItems::Baseline:
                    if (item.baseline_shares)
                        cross_pos = item.baseline_from_end ? height_of_line - item.outer_cross() - item.baseline_shift
                                                           : item.baseline_shift;
                    break;
                case AlignItems::Auto:
                case AlignItems::Normal: // never here: item_alignment made it stretch
                case AlignItems::FlexStart:
                    break;
                }
                float const x = horizontal ? content_x + main_cursor
                                           : content_x + cross_cursor + cross_pos;
                float const y = horizontal ? content_y + cross_cursor + cross_pos
                                           : content_y + main_cursor;
                place_flex_item(item, horizontal, x, y, content_width, list_depth, fragment,
                    style.direction == css::Direction::Rtl);
                main_cursor += item.outer_main() + between;
            }
            cross_cursor += height_of_line + line_gap;
        }

        // The content height: written, else the lines' extent for a row and
        // the items' for a column.
        if (definite_height)
            return *definite_height;
        if (horizontal) {
            float total = cross_gap * static_cast<float>(lines.size() - 1);
            for (float const size : line_cross)
                total += size;
            return total;
        }
        return extent_main;
    }

    // Declared after the aggregate's initialisers, like the maps above.
    // While a box's widths are measured rather than laid out: the height of
    // the block it would sit in, when that is definite — a grid area's, when
    // the grid asks what an item in a sized row contributes. A percentage
    // height in the measured box resolves against it, and the box's own
    // definite height is what its children see in turn. Laying out
    // anything sets it aside.
    mutable std::optional<float> measuring_height;
    struct MeasuringHeight {
        std::optional<float>& slot;
        std::optional<float> saved;
        MeasuringHeight(std::optional<float>& at, std::optional<float> value)
            : slot(at)
            , saved(std::exchange(at, value))
        {
        }
        ~MeasuringHeight() { slot = saved; }
        MeasuringHeight(MeasuringHeight const&) = delete;
        MeasuringHeight& operator=(MeasuringHeight const&) = delete;
    };
    // Declared after the aggregate's initialisers too: the pictures the
    // stylesheets name, by URL, for a marker drawn as one.
    BackgroundImages const* css_images = nullptr;
    // The marker boxes made so far, by the item's style (marker_style).
    mutable std::map<ComputedStyle const*, ComputedStyle const*> marker_styles = {};
    mutable std::vector<SpanScope> span_scopes = {};
    // A box whose height its containing block settled before its width is
    // measured (two offsets of a positioned box): the height what is inside
    // it measures in.
    mutable std::optional<std::pair<dom::Element const*, float>> settled_height_of = std::nullopt;
    // Where the intrinsic widths of spanners go while a multi-column
    // container measures its columns' content.
    mutable Intrinsic* spanner_sink = nullptr;
    // The tracks a parent grid gives each subgrid it is laying out.
    mutable std::map<dom::Element const*, SubgridFrame> subgrid_frames = {};

    // The closed details whose hidden contents are being laid out, where
    // hidden_by_details lets them through.
    mutable dom::Element const* details_shown = nullptr;


    mutable std::unordered_map<IntrinsicKey, Intrinsic, IntrinsicKeyHash> intrinsic_kept {};
    mutable std::unordered_map<BoxKey, KeptBox, BoxKeyHash> boxes_kept {};
    // Whether an element's measurements read what changes apart from its
    // styles and marks — a control's state, a remembered size — anywhere in
    // it (volatile_inside), by element, for this layout.
    mutable std::unordered_map<dom::Element const*, bool> volatile_kept {};
    mutable std::unordered_map<dom::Element const*, bool> embeds_kept {};
    mutable std::unordered_map<dom::Element const*, std::uint8_t> out_of_flow_kept {};
    bool keep_boxes = true;
    // The boxes kept from the page's layouts before this one, and the style
    // clock now: an entry stands while nothing in its element has been marked
    // since its own clock.
    LayoutCache::Impl* earlier_boxes = nullptr;
    std::uint32_t clock = 0;
    // Where things are scrolled to as the page is laid out, and the boxes
    // this layout placed by that (LayoutResult::scroll_placed).
    LaidOutScrolls const* laid_out_scrolls = nullptr;
    mutable LayoutResult::ScrollPlaced scroll_placed {};
    // The option each box with fallbacks was placed by, for the document to
    // remember when resize observations are made.
    mutable std::vector<dom::Document::TryCandidate> try_candidates {};
    // The elements placed that hold a remembered scroll offset.
    mutable std::vector<dom::Element const*> anchors_remembered {};
    // How many boxes it has placed by an anchor: a box that holds one is
    // not kept for the next layout, its anchors being anywhere on the page.
    mutable unsigned anchored_placed = 0;
};

// ---- HTML §15.6: frames and framesets

// One entry of a frameset's rows or cols: a number and its unit.
struct FrameDimension {
    enum class Unit { Absolute, Percentage, Relative };
    double number = 0;
    Unit unit = Unit::Absolute;
};

// HTML's rules for parsing a list of dimensions (§2.3.4.6): comma
// separated; each an integer with an optional fraction, then % for a
// percentage or * for a relative share, else pixels; an empty token is
// one relative share.
std::vector<FrameDimension> parse_dimension_list(std::string_view text)
{
    if (!text.empty() && text.back() == ',')
        text.remove_suffix(1);
    std::vector<FrameDimension> out;
    std::size_t start = 0;
    for (;;) {
        std::size_t const comma = text.find(',', start);
        std::string_view const token
            = text.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
        FrameDimension entry;
        std::size_t position = 0;
        auto const digit = [&](std::size_t at) { return at < token.size() && token[at] >= '0' && token[at] <= '9'; };
        auto const space = [&](std::size_t at) {
            return at < token.size()
                && (token[at] == ' ' || token[at] == '\t' || token[at] == '\n' || token[at] == '\f' || token[at] == '\r');
        };
        if (token.empty()) {
            entry.unit = FrameDimension::Unit::Relative;
        } else {
            double value = 0;
            while (digit(position))
                value = value * 10 + (token[position++] - '0');
            if (position < token.size() && token[position] == '.') {
                ++position;
                double scale = 1;
                while (digit(position) || space(position)) {
                    if (digit(position)) {
                        scale /= 10;
                        value += (token[position] - '0') * scale;
                    }
                    ++position;
                }
            }
            while (space(position))
                ++position;
            if (position < token.size() && token[position] == '%')
                entry.unit = FrameDimension::Unit::Percentage;
            else if (position < token.size() && token[position] == '*')
                entry.unit = FrameDimension::Unit::Relative;
            entry.number = value;
        }
        out.push_back(entry);
        if (comma == std::string_view::npos)
            break;
        start = comma + 1;
    }
    return out;
}

// §15.6, a list of dimensions to a list of pixel values: the absolute
// entries first, the percentages next, each kind scaled down when it asks
// for more than is left, and the relative entries sharing the rest.
std::vector<float> size_frame_dimensions(std::vector<FrameDimension> const& input, float dimension)
{
    using Unit = FrameDimension::Unit;
    std::vector<float> out(input.size(), 0.0f);
    double total_percentage = 0;
    double total_relative = 0;
    double total_absolute = 0;
    for (FrameDimension const& entry : input) {
        if (entry.unit == Unit::Percentage)
            total_percentage += entry.number;
        else if (entry.unit == Unit::Relative)
            total_relative += entry.number;
        else
            total_absolute += entry.number;
    }
    double const size = static_cast<double>(dimension);
    double remaining = size;
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i].unit == Unit::Absolute)
            out[i] = static_cast<float>(total_absolute > remaining ? input[i].number * remaining / total_absolute : input[i].number);
    }
    remaining = total_absolute > remaining ? 0 : remaining - total_absolute;
    double const percentage_px = total_percentage * size / 100;
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i].unit == Unit::Percentage)
            out[i] = static_cast<float>(
                percentage_px > remaining ? input[i].number * remaining / total_percentage : input[i].number * size / 100);
    }
    remaining = percentage_px > remaining ? 0 : remaining - percentage_px;
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i].unit == Unit::Relative && total_relative > 0)
            out[i] = static_cast<float>(input[i].number * remaining / total_relative);
    }
    return out;
}

dom::Element const* parent_frameset(dom::Element const& element)
{
    dom::Node const* const parent = element.parent();
    if (parent && parent->is_element() && static_cast<dom::Element const*>(parent)->is_html("frameset"))
        return static_cast<dom::Element const*>(parent);
    return nullptr;
}

// §15.6: whether a frameset or a frame has a border — its frameborder
// attribute's first character, else its parent frameset's answer, else yes.
bool frameset_has_border(dom::Element const& element)
{
    if (dom::Attr const* const attribute = element.find_attribute("frameborder")) {
        std::string const& value = attribute->value;
        return !value.empty() && (value.front() == '1' || value.front() == 'y' || value.front() == 'Y');
    }
    if (dom::Element const* const parent = parent_frameset(element))
        return frameset_has_border(*parent);
    return true;
}

// The width of a frameset's borders: its border attribute as a
// non-negative integer, else its parent frameset's, else six pixels, as
// browsers draw them.
float frameset_border_width(dom::Element const& element)
{
    if (dom::Attr const* const attribute = element.find_attribute("border")) {
        std::string_view text = attribute->value;
        while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\f' || text.front() == '\r'))
            text.remove_prefix(1);
        if (!text.empty() && text.front() == '+')
            text.remove_prefix(1);
        if (!text.empty() && text.front() >= '0' && text.front() <= '9') {
            float width = 0;
            for (char const c : text) {
                if (c < '0' || c > '9')
                    break;
                width = std::min(width * 10 + (c - '0'), 1000.0f);
            }
            return width;
        }
    }
    if (dom::Element const* const parent = parent_frameset(element))
        return frameset_border_width(*parent);
    return 6;
}

// §15.6: the frame border color — the element's bordercolor, which the
// presentational hint put on its border color, else its parent frameset's,
// else gray.
Color frameset_border_color(Layouter& layouter, dom::Element const& element)
{
    if (ComputedStyle const* const style = layouter.style_of(element); style && !style->border_top.current_color)
        return style->border_top.color;
    if (dom::Element const* const parent = parent_frameset(element))
        return frameset_border_color(layouter, *parent);
    return Color::rgb(128, 128, 128);
}

// §15.6: the frameset laid out as a grid over (x, y, width, height) — the
// rows and cols sized by the attributes once the borders between them are
// taken out, a frame or a nested frameset in each cell in tree order, an
// empty cell where the children run out, and the borders as boxes of the
// frame border color. A frame's cell is its image box, which the shell
// fills with the frame's document.
Box layout_frameset(Layouter& layouter, dom::Element const& frameset, float x, float y, float width, float height)
{
    Box box;
    box.element = &frameset;
    box.style = layouter.style_of(frameset);
    box.x = x;
    box.y = y;
    box.width = width;
    box.height = height;
    auto const list = [&](char const* name) {
        std::vector<FrameDimension> entries;
        if (dom::Attr const* const attribute = frameset.find_attribute(name))
            entries = parse_dimension_list(attribute->value);
        for (FrameDimension& entry : entries) {
            if (entry.unit == FrameDimension::Unit::Relative && entry.number == 0)
                entry.number = 1;
        }
        if (entries.empty())
            entries.push_back(FrameDimension { 1, FrameDimension::Unit::Relative });
        return entries;
    };
    std::vector<FrameDimension> const cols = list("cols");
    std::vector<FrameDimension> const rows = list("rows");
    float const border = frameset_has_border(frameset) ? frameset_border_width(frameset) : 0.0f;
    std::vector<float> const col_sizes
        = size_frame_dimensions(cols, std::max(0.0f, width - border * static_cast<float>(cols.size() - 1)));
    std::vector<float> const row_sizes
        = size_frame_dimensions(rows, std::max(0.0f, height - border * static_cast<float>(rows.size() - 1)));
    std::vector<dom::Element const*> children;
    for (dom::Node const* child : frameset.children()) {
        if (!child->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*child);
        if (element.is_html("frame") || element.is_html("frameset"))
            children.push_back(&element);
    }
    std::size_t next = 0;
    float cy = y;
    for (float const row_height : row_sizes) {
        float cx = x;
        for (float const col_width : col_sizes) {
            if (next < children.size()) {
                dom::Element const& child = *children[next++];
                if (child.is_html("frameset")) {
                    box.children.push_back(layout_frameset(layouter, child, cx, cy, col_width, row_height));
                } else {
                    Box frame;
                    frame.element = &child;
                    frame.style = layouter.style_of(child);
                    frame.x = cx;
                    frame.y = cy;
                    frame.width = col_width;
                    frame.height = row_height;
                    frame.image = Fragment::ImageBox { nullptr, cx, cy, col_width, row_height, std::nullopt };
                    box.children.push_back(std::move(frame));
                }
            }
            cx += col_width + border;
        }
        cy += row_height + border;
    }
    if (border > 0) {
        Color const color = frameset_border_color(layouter, frameset);
        float at = x;
        for (std::size_t i = 0; i + 1 < col_sizes.size(); ++i) {
            at += col_sizes[i];
            Box line;
            line.x = at;
            line.y = y;
            line.width = border;
            line.height = height;
            line.background = color;
            box.children.push_back(std::move(line));
            at += border;
        }
        at = y;
        for (std::size_t i = 0; i + 1 < row_sizes.size(); ++i) {
            at += row_sizes[i];
            Box line;
            line.x = x;
            line.y = at;
            line.width = width;
            line.height = border;
            line.background = color;
            box.children.push_back(std::move(line));
            at += border;
        }
    }
    return box;
}

// The first box an element made, in tree order, held by its parent alone
// so it can be changed (each box on the way to it too); null when it made
// none.
Box const* find_box_of(Box const& within, dom::Element const& element)
{
    if (within.element == &element)
        return &within;
    for (Box const& child : within.skipped) {
        if (Box const* const found = find_box_of(child, element))
            return found;
    }
    for (Box const& child : within.children) {
        if (Box const* const found = find_box_of(child, element))
            return found;
    }
    return nullptr;
}
Box* box_of(Box& within, dom::Element const& element)
{
    if (within.element == &element)
        return &within;
    for (BoxList* list : { &within.skipped, &within.children }) {
        for (BoxLink& child : list->links()) {
            if (find_box_of(*child, element))
                return box_of(child.edit(), element);
        }
    }
    return nullptr;
}

// The tree readers get, made once from the one layout built: every box
// where its links' moves put it. A box nothing else holds (no kept result
// shares it) is moved, not copied.
Fragment materialize(Box&& box, float dx, float dy);
Fragment materialize(Box const& box, float dx, float dy);
Fragment materialize(BoxLink&& link, float dx, float dy)
{
    float const ldx = link.dx();
    float const ldy = link.dy();
    std::shared_ptr<Box const> node = link.release();
    if (node.use_count() == 1)
        return materialize(std::move(const_cast<Box&>(*node)), dx + ldx, dy + ldy);
    return materialize(*node, dx + ldx, dy + ldy);
}
Fragment materialize(Box&& box, float dx, float dy)
{
    Fragment out;
    static_cast<FragmentData&>(out) = std::move(static_cast<FragmentData&>(box));
    if (dx != 0 || dy != 0)
        shift_own(out, dx, dy);
    out.children.reserve(box.children.size());
    for (BoxLink& child : box.children.links())
        out.children.push_back(materialize(std::move(child), dx, dy));
    out.skipped.reserve(box.skipped.size());
    for (BoxLink& child : box.skipped.links())
        out.skipped.push_back(materialize(std::move(child), dx, dy));
    return out;
}
Fragment materialize(Box const& box, float dx, float dy)
{
    Fragment out;
    static_cast<FragmentData&>(out) = box;
    if (dx != 0 || dy != 0)
        shift_own(out, dx, dy);
    out.children.reserve(box.children.size());
    for (BoxLink const& child : box.children.links())
        out.children.push_back(materialize(child.laid(), dx + child.dx(), dy + child.dy()));
    out.skipped.reserve(box.skipped.size());
    for (BoxLink const& child : box.skipped.links())
        out.skipped.push_back(materialize(child.laid(), dx + child.dx(), dy + child.dy()));
    return out;
}

// Whether an element with display: inline is still an atomic box on its
// line: a picture, an embedded document, a control or an <svg>.
bool replaced_inline(dom::Element const* element)
{
    return element
        && (element->is_html("img") || element->is_html("video") || element->is_html("canvas")
            || element->is_html("iframe") || element->is_html("embed") || element->is_html("object")
            || element->is_html("input") || element->is_html("select") || element->is_html("textarea")
            || element->is_svg("svg"));
}

// What the last remembered sizes are taken from (css-sizing-4 §6.3): each
// element given a principal box — not a non-atomic inline, not a
// table-internal box — that has contain-intrinsic-size: auto on an axis and
// whose contents are not skipped, with its content box in its own axes,
// its first fragment's. One laid out with no auto on either axis loses
// the size it remembered, as its box is made. Skipped contents are not
// rendered, and remember nothing.
void gather_remembered(Fragment const& fragment, float containing_width,
    std::vector<dom::Document::RememberedCandidate>& out, std::unordered_set<dom::Element const*>& seen)
{
    float inner_width = containing_width;
    if (css::ComputedStyle const* const style = fragment.style) {
        float const padding_left = std::max(0.0f, resolve(style->padding_left, containing_width));
        float const padding_right = std::max(0.0f, resolve(style->padding_right, containing_width));
        float const padding_top = std::max(0.0f, resolve(style->padding_top, containing_width));
        float const padding_bottom = std::max(0.0f, resolve(style->padding_bottom, containing_width));
        float const width = std::max(0.0f,
            fragment.width - style->border_left.width - style->border_right.width - padding_left - padding_right);
        float const height = std::max(0.0f,
            fragment.height - style->border_top.width - style->border_bottom.width - padding_top - padding_bottom);
        inner_width = width;
        dom::Element const* const element = fragment.element;
        bool const principal = element && !(style->display == css::Display::Inline && !replaced_inline(element))
            && !(css::is_table_internal(style->display) && style->display != css::Display::TableCaption);
        if (principal && seen.insert(element).second) {
            bool const automatic = style->contain_intrinsic_width.automatic || style->contain_intrinsic_height.automatic;
            if (!automatic) {
                element->last_remembered_size.reset();
            } else if (style->content_visibility != css::ComputedStyle::ContentVisibility::Hidden) {
                bool const vertical = css::is_vertical(style->writing_mode);
                out.push_back({ element, { vertical ? height : width, vertical ? width : height } });
            }
        }
    }
    for (Fragment const& child : fragment.children)
        gather_remembered(child, inner_width, out, seen);
}

} // namespace

namespace {

LayoutResult lay_out_document(dom::Document const& document, css::StyleMap const& styles, float viewport_width,
    ImageMap const* images, ControlStates const* controls, float viewport_height, float device_scale,
    EmbeddedStates const* embedded, BackgroundImages const* css_images, bool keep_boxes, LayoutCache* cache,
    LaidOutScrolls const* scrolls);
void follow_anchors(Fragment& root, ScrollOffsets const* box_scrolls, ScrollOffset const* page);

// SASHFOLD_CHECK_LAYOUT: a layout that took boxes it had laid out already is
// laid out again without, and the first place the two differ is printed —
// the proof that what is kept is what would have been made.
std::optional<std::string> first_fragment_difference(Fragment const& a, Fragment const& b, std::string const& path)
{
    auto const far = [](float p, float q) { return std::fabs(p - q) > 0.01f; };
    std::string const here = path + "/" + (a.element ? a.element->local_name() : std::string("~"));
    if (a.element != b.element)
        return here + ": another element";
    if (far(a.x, b.x) || far(a.y, b.y) || far(a.width, b.width) || far(a.height, b.height))
        return here + ": box " + std::to_string(a.x) + "," + std::to_string(a.y) + " " + std::to_string(a.width) + "x"
            + std::to_string(a.height) + " against " + std::to_string(b.x) + "," + std::to_string(b.y) + " "
            + std::to_string(b.width) + "x" + std::to_string(b.height);
    if (a.runs.size() != b.runs.size())
        return here + ": " + std::to_string(a.runs.size()) + " runs against " + std::to_string(b.runs.size());
    for (std::size_t i = 0; i < a.runs.size(); ++i) {
        if (a.runs[i].text != b.runs[i].text || far(a.runs[i].x, b.runs[i].x) || far(a.runs[i].baseline_y, b.runs[i].baseline_y))
            return here + ": run " + std::to_string(i);
    }
    if (a.children.size() != b.children.size() || a.skipped.size() != b.skipped.size())
        return here + ": " + std::to_string(a.children.size()) + " children against " + std::to_string(b.children.size());
    if (static_cast<bool>(a.transform) != static_cast<bool>(b.transform) || static_cast<bool>(a.image) != static_cast<bool>(b.image))
        return here + ": transform or picture";
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        if (std::optional<std::string> found = first_fragment_difference(a.children[i], b.children[i], here))
            return found;
    }
    for (std::size_t i = 0; i < a.skipped.size(); ++i) {
        if (std::optional<std::string> found = first_fragment_difference(a.skipped[i], b.skipped[i], here))
            return found;
    }
    return std::nullopt;
}

}

LayoutResult layout_document(dom::Document const& document, css::StyleMap const& styles,
    float viewport_width, ImageMap const* images, ControlStates const* controls, float viewport_height,
    float device_scale, EmbeddedStates const* embedded, BackgroundImages const* css_images, LayoutCache* cache,
    LaidOutScrolls const* scrolls)
{
    LayoutResult result = lay_out_document(document, styles, viewport_width, images, controls, viewport_height, device_scale,
        embedded, css_images, true, cache, scrolls);
    // =2: every layout, laid out again with nothing kept either time — what
    // tells a difference the keeping made from one layout always makes.
    static int const checked = [] { char const* const value = std::getenv("SASHFOLD_CHECK_LAYOUT"); return value && *value ? std::atoi(value) : 0; }();
    if (checked == 2) {
        LayoutResult first = lay_out_document(document, styles, viewport_width, images, controls, viewport_height, device_scale,
            embedded, css_images, false, nullptr, scrolls);
        LayoutResult const second = lay_out_document(document, styles, viewport_width, images, controls, viewport_height,
            device_scale, embedded, css_images, false, nullptr, scrolls);
        if (std::optional<std::string> const found = first_fragment_difference(first.root, second.root, ""))
            std::cerr << "layout check: two whole layouts differ at " + *found + "\n";
    }
    if (checked == 1 && t_census.boxes_kept > 0) {
        std::uint64_t const kept = t_census.boxes_kept;
        LayoutResult const whole = lay_out_document(document, styles, viewport_width, images, controls, viewport_height,
            device_scale, embedded, css_images, false, nullptr, scrolls);
        if (std::optional<std::string> const found = first_fragment_difference(result.root, whole.root, ""))
            std::cerr << "layout check: " + std::to_string(kept) + " boxes kept, differs at " + *found + "\n";
    }
    return result;
}

namespace {

LayoutResult lay_out_document(dom::Document const& document, css::StyleMap const& styles, float viewport_width,
    ImageMap const* images, ControlStates const* controls, float viewport_height, float device_scale,
    EmbeddedStates const* embedded, BackgroundImages const* css_images, bool keep_boxes, LayoutCache* cache,
    LaidOutScrolls const* scrolls)
{
    t_census = {};
    std::uint64_t const copied_before = t_boxes_copied;
    auto const census_started = std::chrono::steady_clock::now();
    struct CensusReport {
        std::chrono::steady_clock::time_point started;
        css::StyleMap const& styles;
        std::uint64_t copied_before;
        ~CensusReport()
        {
            if (!layout_traced())
                return;
            double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            if (ms < 5)
                return;
            LayoutCensus const& c = t_census;
            std::cerr << "layout: " + std::to_string(static_cast<long>(ms)) + " ms, " + std::to_string(styles.size()) + " styles, "
                    + std::to_string(c.blocks) + " blocks (" + std::to_string(c.boxes_kept) + " kept, "
                    + std::to_string(t_boxes_copied - copied_before) + " copied), " + std::to_string(c.lines) + " line runs in "
                    + std::to_string(static_cast<long>(c.lines_ms)) + " ms, " + std::to_string(c.intrinsics) + " intrinsic sizes in "
                    + std::to_string(static_cast<long>(c.intrinsics_ms)) + " ms, " + std::to_string(c.measures) + " measures in "
                    + std::to_string(static_cast<long>(c.measures_ms)) + " ms\n";
            std::vector<std::pair<dom::Element const*, std::pair<int, int>>> most(c.per_element.begin(), c.per_element.end());
            std::sort(most.begin(), most.end(), [](auto const& a, auto const& b) { return a.second.first > b.second.first; });
            std::map<int, int> histogram;
            for (auto const& entry : most)
                ++histogram[std::min(entry.second.first, 9)];
            std::string line = "layout: not kept: clamps " + std::to_string(c.why[0]) + " spanner " + std::to_string(c.why[1]) + " details "
                + std::to_string(c.why[2]) + " frame " + std::to_string(c.why[3]) + " out-of-flow " + std::to_string(c.why[4]) + " misses "
                + std::to_string(c.why[5]) + "; elements by times laid out:";
            for (auto const& [times, count] : histogram)
                line += " " + std::to_string(times) + (times == 9 ? "+" : "") + "x" + std::to_string(count);
            for (std::size_t i = 0; i < std::min<std::size_t>(5, most.size()); ++i) {
                dom::Attr const* const classes = most[i].first->find_attribute("class");
                line += " | <" + most[i].first->local_name() + (classes ? " " + classes->value.substr(0, 40) : std::string()) + "> "
                    + std::to_string(most[i].second.first) + " (" + std::to_string(most[i].second.second) + " own)";
            }
            std::cerr << line + "\n";
        }
    } const census_report { census_started, styles, copied_before };
    LayoutResult result;
    result.canvas_background = Color::rgb(255, 255, 255);
    result.device_scale = device_scale > 0 ? device_scale : 1.0f;
    result.viewport_width = viewport_width;
    result.viewport_height = viewport_height;

    // The document element, whatever it is: HTML's html, the <svg> of an
    // SVG document, the root of any other XML document.
    dom::Element const* html = nullptr;
    for (dom::Node const* child : document.children()) {
        if (child->is_element()) {
            html = static_cast<dom::Element const*>(child);
            break;
        }
    }
    if (!html)
        return result;

    Layouter layouter { styles, {}, images, controls, embedded, device_scale > 0 ? device_scale : 1.0f, {}, {}, {}, 0, {}, {},
        css::WritingMode::HorizontalTb, 0, 0, {}, {}, {}, {}, 0, {}, {} };
    layouter.css_images = css_images;
    layouter.keep_boxes = keep_boxes;
    layouter.earlier_boxes = keep_boxes && cache ? &cache->impl() : nullptr;
    layouter.laid_out_scrolls = scrolls;
    layouter.clock = document.style_clock();
    // What this layout laid out goes to the page's next one; a cache grown
    // far past what one layout keeps (entries of elements long gone) is
    // started afresh.
    struct KeepAcross {
        Layouter& layouter;
        ~KeepAcross()
        {
            if (!layouter.earlier_boxes)
                return;
            auto& boxes = layouter.earlier_boxes->boxes;
            // What is let go of — the earlier layout's boxes this one did not
            // take — is freed off the page's thread.
            std::vector<KeptBox> replaced;
            if (boxes.size() > 4 * layouter.boxes_kept.size() + 1024) {
                release_later(std::move(boxes));
                boxes = {};
            }
            // A box with an object, an embed or a frame in it reads what was
            // decided about each (its fallback shown or not, its document's
            // size), which no mark on the tree says has changed: such boxes
            // are kept within a layout, not across.
            for (auto& [key, kept] : layouter.boxes_kept) {
                if (layouter.embeds_inside(*key.element))
                    continue;
                auto [at, made] = boxes.try_emplace(key, std::move(kept));
                if (!made) {
                    replaced.push_back(std::move(at->second));
                    at->second = std::move(kept);
                }
            }
            release_later(std::move(replaced));
            release_later(std::move(layouter.boxes_kept));
            layouter.boxes_kept = {};
            auto& intrinsics = layouter.earlier_boxes->intrinsics;
            if (intrinsics.size() > 4 * layouter.intrinsic_kept.size() + 1024)
                intrinsics.clear();
            for (auto const& [key, widths] : layouter.intrinsic_kept) {
                if (!layouter.volatile_inside(*key.element))
                    intrinsics.insert_or_assign(key, KeptIntrinsic { widths, layouter.clock });
            }
        }
    } const keep_across { layouter };
    // The whole page is laid out in the root's own writing mode — which the
    // resolver has already taken from body where there is one — so the
    // frame is settled before a single style is read: everything after this
    // sees a box's inline axis as its width and its block axis as its
    // height, and the fragments are turned back at the end.
    ComputedStyle const* physical_root = nullptr;
    if (auto const it = styles.find(html); it != styles.end())
        physical_root = &it->second;
    if (!physical_root || physical_root->display == Display::None)
        return result;
    css::WritingMode const page_mode = physical_root->writing_mode;
    layouter.frame_mode = page_mode;
    // The viewport, for an orthogonal flow with nothing definite of its
    // own to measure against: a vertical one reads down the page, so what
    // it has room for is the viewport.s height.
    layouter.viewport_inline = viewport_width;
    layouter.viewport_block = viewport_height > 0 ? viewport_height : viewport_width;
    bool const vertical = css::is_vertical(page_mode);
    // A vertical page reads down what a horizontal one reads across, so the
    // room it has for a line is the viewport's height; with no viewport
    // height known there is nothing better than its width.
    float const frame_width
        = vertical ? (viewport_height > 0 ? viewport_height : viewport_width) : viewport_width;
    float const frame_height = vertical ? viewport_width : viewport_height;
    ComputedStyle const* html_style = layouter.style_of(*html);
    if (!html_style)
        return result;

    // HTML §15.6: a document whose body is a frameset is the frameset's
    // grid, the size of the viewport, and nothing else — no body and no
    // scrolling, each frame's document drawn into its cell.
    for (dom::Node const* child : html->children()) {
        if (!child->is_element() || !static_cast<dom::Element const*>(child)->is_html("frameset"))
            continue;
        auto const& frameset = static_cast<dom::Element const&>(*child);
        ComputedStyle const* const frameset_style = layouter.style_of(frameset);
        if (!frameset_style || frameset_style->display == Display::None)
            break;
        result.root = Fragment {};
        result.root.element = html;
        result.root.style = html_style;
        result.root.width = viewport_width;
        result.root.height = viewport_height > 0 ? viewport_height : viewport_width;
        result.root.children.push_back(materialize(Box(layout_frameset(layouter, frameset, 0, 0, result.root.width, result.root.height)), 0, 0));
        result.page_height = result.root.height;
        result.owned_styles = std::move(layouter.owned_styles);
        return result;
    }

    // Background propagation (css-backgrounds-3 §2.11.2): html's whole
    // background paints the canvas, color and pictures alike. Only when
    // html has none at all — transparent and no image — does body's go
    // there instead (and body then skips its own color).
    auto const has_background = [](ComputedStyle const& s) {
        if (s.background_color.a != 0)
            return true;
        if (!s.background_images)
            return false;
        for (css::BackgroundImage const& image : *s.background_images) {
            if (!image.none())
                return true;
        }
        return false;
    };
    // A box with a picture but no color of its own leaves the canvas the
    // white it started as, and lays its picture over that.
    if (has_background(*html_style)) {
        if (html_style->background_color.a != 0) {
            result.canvas_background = html_style->background_color;
            result.canvas_background_given = true;
        }
    } else {
        for (dom::Node const* child : html->children()) {
            if (child->is_element() && static_cast<dom::Element const*>(child)->is_html("body")) {
                if (ComputedStyle const* body = layouter.style_of(
                        *static_cast<dom::Element const*>(child));
                    body && has_background(*body)) {
                    if (body->background_color.a != 0) {
                        result.canvas_background = body->background_color;
                        result.canvas_background_given = true;
                    }
                    result.canvas_background_from_body = true;
                }
            }
        }
    }

    // The root's formatting context holds the page's floats, and the page
    // reaches around them.
    FloatContext root_floats;
    // The initial containing block collects the absolutely positioned boxes
    // with no positioned ancestor; the fixed ones join them. It has the
    // viewport's size, or the page's height when no viewport height is known.
    layouter.absolute_stack.emplace_back();
    layouter.absolute_holds_fixed.push_back(0);
    // The initial containing block has the viewport's height: the root's
    // percentage height resolves against it.
    BlockOptions root_options;
    if (frame_height > 0)
        root_options.containing_height = frame_height;
    // The initial containing block reads the way the root element does
    // (css-writing-modes-4 §3.1), so a narrow <html> in an rtl document
    // settles against the viewport's right edge.
    root_options.containing_rtl = html_style->direction == css::Direction::Rtl;
    // The root's margins collapse with nothing (CSS 2.1 §8.3.1): its box
    // starts below its own top margin, as a child's starts where its
    // parent's flow puts it, margin and all.
    float const root_top = resolve(html_style->margin_top, frame_width);
    Box root = layouter.layout_block(*html, *html_style, 0, root_top, frame_width, 0, root_floats, root_options);
    if (std::optional<float> const bottom = root_floats.lowest_bottom())
        root.height = std::max(root.height, *bottom - root.y);
    float frame_block_extent = root.y + root.height
        + resolve(html_style->margin_bottom, frame_width);
    {
        std::vector<Layouter::OutOfFlow> boxes = std::move(layouter.absolute_stack.back());
        layouter.absolute_stack.pop_back();
        layouter.absolute_holds_fixed.pop_back();
        boxes.insert(boxes.end(), layouter.fixed_boxes.begin(), layouter.fixed_boxes.end());
        layouter.fixed_boxes.clear();
        // Placing one lays it out, and that can find more: a fixed box inside
        // a fixed box — a dialog laid over a page whose body was itself fixed
        // to hold the page still under it — is only met while its ancestor
        // is being placed here. They are placed in turn, until none is left.
        for (int round = 0; !boxes.empty() && round < 16; ++round) {
            float const icb_height = frame_height > 0 ? frame_height : frame_block_extent;
            std::size_t const placed_from = root.children.size();
            layouter.place_out_of_flow(boxes, 0, 0, frame_width, icb_height, root, 0,
                html_style->direction == css::Direction::Rtl, true);
            for (Box const& child : root.children) {
                if (child.positioned)
                    frame_block_extent = std::max(frame_block_extent, child.y + child.height);
            }
            // A fixed box is placed against the viewport and painted where it
            // stands in the tree: each one just placed goes under the nearest
            // ancestor of its element that forms a stacking context, when
            // there is one below the root. The last first, so that taking
            // one out moves none still to be looked at.
            // They are taken out first and put in afterwards, in the order
            // they were placed — the tree's — so that of two fixed boxes
            // under one ancestor (a dialog's backdrop, then the dialog) the
            // later one still paints over the earlier.
            std::vector<std::pair<dom::Element const*, BoxLink>> moved;
            for (std::size_t i = root.children.size(); i > placed_from; --i) {
                BoxLink& placed = root.children.links()[i - 1];
                if (!placed->fixed || !placed->element)
                    continue;
                dom::Element const* home = nullptr;
                for (dom::Node const* up = dom::flat_parent(*placed->element); up && !home; up = dom::flat_parent(*up)) {
                    if (!up->is_element())
                        continue;
                    Box const* const found = find_box_of(root, static_cast<dom::Element const&>(*up));
                    if (found && found != &root && found->stacking_context)
                        home = static_cast<dom::Element const*>(up);
                }
                if (!home)
                    continue;
                moved.emplace_back(home, std::move(placed));
                root.children.erase(root.children.begin() + static_cast<std::ptrdiff_t>(i - 1));
            }
            for (auto entry = moved.rbegin(); entry != moved.rend(); ++entry) {
                // Found again each time: putting one in can move the boxes
                // around the next one's home.
                if (Box* const home = box_of(root, *entry->first))
                    home->children.push_back(std::move(entry->second));
            }
            boxes = std::move(layouter.fixed_boxes);
            layouter.fixed_boxes.clear();
        }
    }
    result.root = materialize(std::move(root), 0, 0);
    // How far each box that scrolls can be moved to show the rest of what
    // is inside it. Before the sticky pass, because a box that sticks does
    // not add to what scrolling can reveal: it is held inside the
    // scrollport by definition.
    Layouter::Reach const reach = layouter.settle_scroll(result.root, frame_width);
    // The viewport scrolls over everything that can be reached in it, not
    // over the root's own box alone (css-overflow-3 §2.2): a page whose
    // html and body are `height: 100%` holds content that runs out of the
    // bottom of both, and a reader scrolls down to it in every engine. What
    // a box that scrolls or clips holds is not part of it — the walk stops
    // there — so a body that hides its overflow still holds the page still.
    if (!vertical)
        frame_block_extent = std::max(frame_block_extent, reach.bottom);
    // What sticks, sticks — against the viewport, or against whatever box
    // between it and the sticky one scrolls or clips.
    {
        float const port_block = frame_height > 0 ? frame_height : frame_block_extent;
        Layouter::Edges const viewport { 0, 0, frame_width, port_block };
        Layouter::settle_sticky(result.root, viewport, viewport, nullptr);
    }
    result.page_height = frame_block_extent;
    result.viewport_overflow_x = html_style->viewport_overflow_x;
    result.viewport_overflow_y = html_style->viewport_overflow_y;
    result.vertical = vertical;
    if (vertical) {
        // Back to the page. The lines stack from the viewport's right edge
        // in the -rl modes, which is where a reader of one of them starts,
        // and a page too wide for the viewport runs off to the left as it
        // does in a browser opened at the top of the document.
        Layouter::ToPage turn;
        turn.flip_inline = css::inline_runs_up(page_mode);
        turn.flip_block = css::blocks_run_left(page_mode);
        turn.inline_edge = turn.flip_inline ? frame_width : 0.0f;
        turn.block_edge = turn.flip_block ? viewport_width : 0.0f;
        layouter.to_page(result.root, turn);
        result.page_height = result.root.y + result.root.height
            + resolve(physical_root->margin_bottom, viewport_width);
    }
    Layouter::apply_perspectives(result.root);
    {
        std::vector<dom::Document::RememberedCandidate> candidates;
        std::unordered_set<dom::Element const*> seen;
        gather_remembered(result.root, result.root.width, candidates, seen);
        document.remembered_candidates = std::move(candidates);
        document.try_candidates = std::move(layouter.try_candidates);
        if (scrolls) {
            // A box that was not placed this time has stopped making one:
            // it is placed afresh when it next does.
            std::vector<dom::Element const*>& kept = layouter.anchors_remembered;
            std::sort(kept.begin(), kept.end());
            kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
            for (dom::Element const* const element : document.anchor_remembering) {
                if (!std::binary_search(kept.begin(), kept.end(), element))
                    element->anchor_remembered.reset();
            }
            document.anchor_remembering = std::move(kept);
        }
    }
    // The anonymous boxes' styles go with the fragments that point at them.
    result.owned_styles = std::move(layouter.owned_styles);
    result.turned_styles = !layouter.turned_styles.empty();
    result.scroll_placed = std::move(layouter.scroll_placed);
    {
        // Which anchored boxes show at all, with nothing scrolled yet.
        ScrollOffsets const none;
        follow_anchors(result.root, &none, nullptr);
    }
    return result;
}

}

bool restyle_in_place(LayoutResult& page, std::span<dom::Element const* const> repainted, css::StyleMap const& styles,
    ImageMap const* images)
{
    // Boxes laid out in a turned frame point at turned copies of their
    // styles, which this cannot reach.
    if (page.vertical || page.turned_styles)
        return false;
    std::unordered_set<dom::Element const*> boxes;
    std::unordered_set<dom::Element const*> pictures;
    for (dom::Element const* element : repainted) {
        if (element->namespace_uri() != dom::ns::svg) {
            boxes.insert(element);
            continue;
        }
        // Inside an <svg> drawn in the page, the change is in its picture,
        // which is drawn again; the outermost <svg> is a box of the page too.
        dom::Element const* outermost = element;
        for (dom::Node const* node = element->parent_or_host(); node && node->is_element(); node = node->parent_or_host()) {
            auto const& above = static_cast<dom::Element const&>(*node);
            if (above.namespace_uri() != dom::ns::svg)
                break;
            outermost = &above;
        }
        if (!outermost->is_svg("svg"))
            return false;
        pictures.insert(outermost);
        if (outermost == element)
            boxes.insert(element);
    }
    bool fits = true;
    std::function<void(Fragment&, ComputedStyle const*)> walk = [&](Fragment& box, ComputedStyle const* parent) {
        if (!fits)
            return;
        if (box.element && box.style && boxes.contains(box.element)) {
            ComputedStyle const& style = *box.style;
            if (style.transformed()) {
                // A box laid out with a transform that turns or scales it
                // takes the new one where it stands; one that was only
                // moved was moved by layout, and must be laid out again,
                // as must one measured against its content box or seen
                // through its parent's perspective.
                css::Transforms const& transforms = *style.transforms;
                bool const turned = (transforms.frame & css::Transforms::frame_turned) != 0;
                bool const content_box = transforms.box == css::TransformBox::ContentBox || transforms.box == css::TransformBox::FillBox;
                if (!box.transform || turned || content_box || (parent && parent->perspective)) {
                    fits = false;
                    return;
                }
                css::Matrix4 const matrix = Layouter::transform_matrix(box, style, 0);
                if (matrix.is_translation_2d()) {
                    fits = false;
                    return;
                }
                box.transform = std::make_shared<css::PlaneTransform const>(css::PlaneTransform::of(matrix));
                box.back_hidden = transforms.backface_hidden && matrix.shows_back();
            } else if (box.transform) {
                fits = false;
                return;
            }
        }
        if (images && box.element && box.image && box.image->bitmap && pictures.contains(box.element)) {
            svg::Pictures const fetched = [images](dom::Element const& image) -> std::shared_ptr<Bitmap const> {
                auto const had = images->find(&image);
                return had == images->end() ? nullptr : had->second.bitmap;
            };
            Bitmap const& was = *box.image->bitmap;
            box.image->bitmap = std::make_shared<Bitmap const>(svg::render(*box.element, styles,
                static_cast<float>(was.width()), static_cast<float>(was.height()), &fetched));
        }
        ComputedStyle const* const own = box.element && box.style ? box.style : parent;
        for (Fragment& child : box.children)
            walk(child, own);
        for (Fragment& child : box.skipped)
            walk(child, own);
    };
    walk(page.root, nullptr);
    return fits;
}


namespace {

// A name for a box in a complaint: its tag, its id where it has one, so a
// line of output points at something a person can find in the source.
std::string name_of(Fragment const& fragment)
{
    if (!fragment.element)
        return "(anonymous box)";
    std::string name(fragment.element->local_name());
    if (dom::Attr const* id = fragment.element->find_attribute("id"))
        name += "#" + id->value;
    return name;
}

bool sane(float value)
{
    return std::isfinite(value);
}

// An inline box is laid out once per line it runs across, so meeting the
// same element again is ordinary there. Everything else is placed once, and
// a second fragment for it means two boxes drawing the same content — at
// the same coordinates, no picture will ever differ. A box is known by its
// style: an element's ::before and ::after are boxes of their own, each
// with the style it was generated from.
bool placed_once(ComputedStyle const* style)
{
    if (!style)
        return false;
    return style->display != css::Display::Inline && style->display != css::Display::None;
}

void check_box(Fragment const& fragment, std::vector<std::string>& faults,
    std::unordered_map<css::ComputedStyle const*, int>& seen)
{
    std::string const name = name_of(fragment);
    if (!sane(fragment.x) || !sane(fragment.y) || !sane(fragment.width) || !sane(fragment.height)) {
        faults.push_back(name + ": box at a coordinate that is not a number");
    } else if (fragment.width < 0 || fragment.height < 0) {
        faults.push_back(name + ": box sized below zero (" + std::to_string(fragment.width) + " by "
            + std::to_string(fragment.height) + ")");
    }
    // display: contents takes the element's box away (CSS Display 3 §2.5):
    // a box in its style is one that should never have been made.
    if (fragment.style && fragment.style->display == css::Display::Contents)
        faults.push_back(name + ": a box for a display: contents element");
    if (fragment.element && placed_once(fragment.style) && (!fragment.slice || fragment.slice->index == 0)) {
        int& count = seen[fragment.style];
        ++count;
        if (count == 2)
            faults.push_back(name + ": placed more than once");
    }
    for (TextRun const& run : fragment.runs) {
        if (!sane(run.x) || !sane(run.baseline_y) || !sane(run.width)) {
            faults.push_back(name + ": a run at a coordinate that is not a number");
            break;
        }
        if (run.width < 0) {
            faults.push_back(name + ": a run of width below zero");
            break;
        }
    }
    for (Fragment const& child : fragment.children)
        check_box(child, faults, seen);
}

} // namespace

bool is_scroll_container(Fragment const& fragment)
{
    return fragment.style && fragment.style->overflow_applies
        && css::scrolls(fragment.style->overflow_x);
}

namespace {

// Moves what a box holds without moving the box: its own lines, and
// everything inside it that travels with them. A fixed box is anchored to
// the viewport and stays where it is; the box's own picture or control
// belongs to the box, not to what it holds.
void shift_contents(Fragment& box, float dx, float dy)
{
    if (dx == 0 && dy == 0)
        return;
    for (TextRun& run : box.runs) {
        run.x += run.swapped ? dy : dx;
        run.baseline_y += run.swapped ? dx : dy;
    }
    // Its lines go up and down with their words. The edges it ends them at
    // are its own box's, and stay.
    for (Fragment::LineBox& line : box.lines) {
        line.baseline += dy;
        line.top += dy;
        line.bottom += dy;
    }
    for (Fragment::ColumnRule& rule : box.column_rules) {
        rule.x += dx;
        rule.top += dy;
        rule.bottom += dy;
    }
    for (Fragment& child : box.children) {
        if (child.fixed)
            continue;
        Layouter::shift_fragment(child, dx, dy);
    }
    for (Fragment& child : box.skipped)
        Layouter::shift_fragment(child, dx, dy);
}

} // namespace

namespace {

void apply_scroll_in(Fragment& root, ScrollOffsets const& offsets, ScrollOffsets& applied)
{
    if (is_scroll_container(root) && root.element) {
        ScrollOffset const want = scroll_of(root, &offsets);
        auto const it = applied.find(root.element);
        ScrollOffset const have = it == applied.end() ? ScrollOffset {} : it->second;
        // Content moves the other way from the offset: scrolling down by
        // twenty shows what was twenty below, so it comes up by twenty.
        shift_contents(root, have.x - want.x, have.y - want.y);
        applied[root.element] = want;
    }
    for (Fragment& child : root.children)
        apply_scroll_in(child, offsets, applied);
    for (Fragment& child : root.skipped)
        apply_scroll_in(child, offsets, applied);
}

// The boxes that follow an anchor's scrolling, moved to where the scrollers
// now stand (css-anchor-position-1 §3.4): by the boxes that scroll where
// `box_scrolls` says how far each has been moved, by the page where `page`
// does. A box is moved before the ones in it, which travel with it. The
// ones that hide with their anchor are gathered into `hiders`.
void follow_scrollers(Fragment& box, ScrollOffsets const* box_scrolls, ScrollOffset const* page, std::vector<Fragment*>& hiders)
{
    for (auto* const list : { &box.children, &box.skipped }) {
        for (Fragment& child : *list) {
            if (child.anchor_follow) {
                FragmentData::AnchorFollow const& follow = *child.anchor_follow;
                if (box_scrolls) {
                    float dx = 0;
                    float dy = 0;
                    for (dom::Element const* const scroller : follow.scrollers) {
                        auto const at = box_scrolls->find(scroller);
                        if (at == box_scrolls->end())
                            continue;
                        dx -= at->second.x;
                        dy -= at->second.y;
                    }
                    dx = follow.across ? dx : 0.0f;
                    dy = follow.down ? dy : 0.0f;
                    if (dx != child.follow_dx || dy != child.follow_dy)
                        Layouter::shift_fragment(child, dx - child.follow_dx, dy - child.follow_dy);
                    child.follow_dx = dx;
                    child.follow_dy = dy;
                }
                if (page && follow.page != 0) {
                    float const dx = follow.across ? -page->x * static_cast<float>(follow.page) : 0.0f;
                    float const dy = follow.down ? -page->y * static_cast<float>(follow.page) : 0.0f;
                    if (dx != child.follow_page_dx || dy != child.follow_page_dy)
                        Layouter::shift_fragment(child, dx - child.follow_page_dx, dy - child.follow_page_dy);
                    child.follow_page_dx = dx;
                    child.follow_page_dy = dy;
                }
                if (follow.hides && !follow.scrollers.empty())
                    hiders.push_back(&child);
            }
            follow_scrollers(child, box_scrolls, page, hiders);
        }
    }
}

void find_fragments(Fragment const& box, std::unordered_map<dom::Element const*, Fragment const*>& wanted, std::size_t& missing)
{
    if (missing == 0)
        return;
    if (box.element) {
        auto const at = wanted.find(box.element);
        if (at != wanted.end() && !at->second) {
            at->second = &box;
            --missing;
        }
    }
    for (Fragment const& child : box.children)
        find_fragments(child, wanted, missing);
    for (Fragment const& child : box.skipped)
        find_fragments(child, wanted, missing);
}

// position-visibility: anchors-visible (§4.4): a box is not shown while the
// scrollers between its anchor and its containing block leave none of the
// anchor in view.
void hide_with_anchors(Fragment const& root, std::vector<Fragment*> const& hiders)
{
    if (hiders.empty())
        return;
    std::unordered_map<dom::Element const*, Fragment const*> where;
    for (Fragment const* const box : hiders) {
        where.emplace(box->anchor_follow->anchor, nullptr);
        for (dom::Element const* const scroller : box->anchor_follow->scrollers)
            where.emplace(scroller, nullptr);
    }
    std::size_t missing = where.size();
    find_fragments(root, where, missing);
    for (Fragment* const box : hiders) {
        FragmentData::AnchorFollow const& follow = *box->anchor_follow;
        Fragment const* const anchor = where[follow.anchor];
        bool hidden = false;
        if (anchor) {
            float left = anchor->x;
            float top = anchor->y;
            float right = anchor->x + anchor->width;
            float bottom = anchor->y + anchor->height;
            bool const empty = anchor->width <= 0 || anchor->height <= 0;
            for (auto scroller = follow.scrollers.rbegin(); scroller != follow.scrollers.rend() && !hidden; ++scroller) {
                Fragment const* const port = where[*scroller];
                if (!port || !port->style)
                    continue;
                css::ComputedStyle const& s = *port->style;
                left = std::max(left, port->x + s.border_left.width);
                top = std::max(top, port->y + s.border_top.width);
                right = std::min(right, port->x + port->width - s.border_right.width);
                bottom = std::min(bottom, port->y + port->height - s.border_bottom.width);
                hidden = empty ? (right < left || bottom < top) : (right <= left || bottom <= top);
            }
        }
        box->anchor_hidden = hidden;
    }
}

void follow_anchors(Fragment& root, ScrollOffsets const* box_scrolls, ScrollOffset const* page)
{
    std::vector<Fragment*> hiders;
    follow_scrollers(root, box_scrolls, page, hiders);
    hide_with_anchors(root, hiders);
}

} // namespace

void apply_scroll(Fragment& root, ScrollOffsets const& offsets, ScrollOffsets& applied)
{
    apply_scroll_in(root, offsets, applied);
    follow_anchors(root, &applied, nullptr);
}

namespace {

// Moves every fixed box down the page by the scroll's change, and nothing
// else. A fixed box holds no other fixed box — each is placed against the
// viewport in the root's own list — but what one holds travels with it in
// any case, so the walk does not go inside.
void shift_fixed(Fragment& box, float dx, float dy)
{
    for (Fragment& child : box.children) {
        if (child.fixed)
            Layouter::shift_fragment(child, dx, dy);
        else
            shift_fixed(child, dx, dy);
    }
}

} // namespace

void apply_page_scroll(LayoutResult& page, float viewport_width, float viewport_height,
    ScrollOffset scroll, ScrollOffset& applied, ScrollOffsets const* box_scrolls)
{
    shift_fixed(page.root, scroll.x - applied.x, scroll.y - applied.y);
    applied = scroll;
    page.viewport_x = scroll.x;
    page.viewport_y = scroll.y;
    follow_anchors(page.root, box_scrolls, &scroll);
    // The sticky pass reads the styles' physical offsets against the
    // fragments, which is only right in the frame they were laid out in: a
    // page in a vertical mode has been turned since, and keeps what the
    // layout settled.
    if (page.vertical)
        return;
    Layouter::Edges const viewport { scroll.x, scroll.y, scroll.x + viewport_width,
        scroll.y + viewport_height };
    Layouter::settle_sticky(page.root, viewport, viewport, box_scrolls);
}

ScrollOffset scroll_of(Fragment const& fragment, ScrollOffsets const* offsets)
{
    if (!offsets || !fragment.element)
        return {};
    auto const it = offsets->find(fragment.element);
    if (it == offsets->end())
        return {};
    // Held inside what there is to reach: a page that has changed shape
    // since the offset was taken may have less of it, or none.
    return ScrollOffset { std::clamp(it->second.x, 0.0f, fragment.scroll_range_x),
        std::clamp(it->second.y, 0.0f, fragment.scroll_range_y) };
}

void shift_fragment(Fragment& fragment, float dx, float dy) { Layouter::shift_fragment(fragment, dx, dy); }
void shift_fragment(Box& box, float dx, float dy) { Layouter::shift_fragment(box, dx, dy); }
Fragment to_fragment(Box&& box) { return materialize(std::move(box), 0, 0); }
Fragment to_fragment(Box const& box) { return materialize(box, 0, 0); }

std::vector<std::string> check_fragments(LayoutResult const& result)
{
    std::vector<std::string> faults;
    std::unordered_map<css::ComputedStyle const*, int> seen;
    check_box(result.root, faults, seen);
    if (!sane(result.page_height) || result.page_height < 0)
        faults.push_back("the page: a height that is not a number at or above zero");
    return faults;
}

}

namespace sashfold::layout {

namespace {

void gather_container_sizes(Fragment const& fragment, float containing_width, css::ContainerSizes& out)
{
    float inner_width = containing_width;
    if (css::ComputedStyle const* const style = fragment.style) {
        // Padding percentages are all of the containing block's width.
        float const padding_left = std::max(0.0f, resolve(style->padding_left, containing_width));
        float const padding_right = std::max(0.0f, resolve(style->padding_right, containing_width));
        float const padding_top = std::max(0.0f, resolve(style->padding_top, containing_width));
        float const padding_bottom = std::max(0.0f, resolve(style->padding_bottom, containing_width));
        float const width = std::max(0.0f,
            fragment.width - style->border_left.width - style->border_right.width - padding_left - padding_right);
        float const height = std::max(0.0f,
            fragment.height - style->border_top.width - style->border_bottom.width - padding_top - padding_bottom);
        inner_width = width;
        constexpr std::uint8_t sized = css::ComputedStyle::container_size | css::ComputedStyle::container_inline_size;
        // Size containment, and so a size to query, is had by no
        // non-atomic inline box and no table-internal box (css-contain-2
        // §3.2): a container of those answers every size feature unknown.
        // A box split into several fragments is measured by its first.
        dom::Element const* const element = fragment.element;
        bool const contained = !(style->display == css::Display::Inline && !replaced_inline(element))
            && !(css::is_table_internal(style->display) && style->display != css::Display::TableCaption);
        if (element && contained && (style->container_type & sized) != 0)
            out.try_emplace(element, css::ContainerSize { width, height });
    }
    for (Fragment const& child : fragment.children)
        gather_container_sizes(child, inner_width, out);
    for (Fragment const& child : fragment.skipped)
        gather_container_sizes(child, inner_width, out);
}

}

css::ContainerSizes container_sizes(LayoutResult const& page)
{
    css::ContainerSizes sizes;
    gather_container_sizes(page.root, page.root.width, sizes);
    return sizes;
}

void settle_containers(css::StyleSet& set, LayoutResult const& page, std::function<void()> const& again)
{
    constexpr int most_rounds = 8;
    for (int round = 0; round < most_rounds; ++round) {
        if (!set.reads_containers() || !set.set_container_sizes(container_sizes(page)))
            return;
        again();
    }
}

}
