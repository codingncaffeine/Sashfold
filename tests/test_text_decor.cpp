#include "Test.h"

#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "layout/SelectionStyle.h"
#include "text/FontManager.h"

#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// Decorations that leave part of their text out (text-decoration-inset and
// text-decoration-skip-spaces), emphasis marks, ruby, and selected text in
// the page's own ::selection. All in the built-in face, every character of
// which is 0.625em wide: 10px at the 16px the pages here are set in.

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document;
    css::StyleMap styles;
    layout::LayoutResult result;
    std::vector<layout::TextRun const*> runs;
};

void gather(layout::Fragment const& box, std::vector<layout::TextRun const*>& out)
{
    for (layout::TextRun const& run : box.runs)
        out.push_back(&run);
    for (layout::Fragment const& child : box.children)
        gather(child, out);
}

Page lay_out(std::string const& body, float width = 800)
{
    Page page;
    page.document = html::parse_document("<!DOCTYPE html><style>body { margin: 0; font: 16px/2 monospace }</style>" + body);
    page.styles = css::resolve_styles(*page.document);
    page.result = layout::layout_document(*page.document, page.styles, width);
    gather(page.result.root, page.runs);
    return page;
}

bool near(float a, float b) { return std::abs(a - b) < 0.05f; }

layout::TextRun const* run_of(Page const& page, std::u32string_view text)
{
    for (layout::TextRun const* const run : page.runs) {
        if (run->text == text)
            return run;
    }
    return nullptr;
}

bool drawn_is(layout::TextRun const* run, float from, float to)
{
    return run && run->decor && !run->decor->drawn.empty() && near(run->decor->drawn[0].from, from) && near(run->decor->drawn[0].to, to);
}

dom::Element* first_of(dom::Node& node, std::string_view name)
{
    if (node.is_element() && static_cast<dom::Element&>(node).is_html(name))
        return static_cast<dom::Element*>(&node);
    for (dom::Node* const child : node.children()) {
        if (dom::Element* const found = first_of(*child, name))
            return found;
    }
    return nullptr;
}

void test_inset()
{
    // The start is the left end, a negative inset reaches past the text.
    Page const plain_ends = lay_out("<u style='text-decoration-inset: 5px -7px'>abcd</u>");
    CHECK(drawn_is(run_of(plain_ends, U"abcd"), 5, 47));
    // Right to left, the start is the right end.
    Page const backward = lay_out("<u dir=rtl style='text-decoration-inset: 5px 0; unicode-bidi: bidi-override'>abcd</u>");
    CHECK(drawn_is(run_of(backward, U"dcba"), 0, 35));
    // Broken over two lines each end is on one of them, unless the breaks
    // are cloned; a percentage is of the whole length then, or the line's.
    Page const slice = lay_out("<u style='text-decoration-inset: 25%'>abcd efgh</u>", 60);
    CHECK(drawn_is(run_of(slice, U"abcd"), 20, 40));
    CHECK(drawn_is(run_of(slice, U"efgh"), 0, 20));
    Page const clone = lay_out("<u style='text-decoration-inset: 25%; box-decoration-break: clone'>abcd efgh</u>", 60);
    CHECK(drawn_is(run_of(clone, U"abcd"), 10, 30));
    CHECK(drawn_is(run_of(clone, U"efgh"), 10, 30));
    // A run in the middle of the box is drawn along whole.
    Page const parts = lay_out("<u style='text-decoration-inset: 6px'>ab<b>cd</b>ef</u>");
    CHECK(drawn_is(run_of(parts, U"ab"), 6, 20));
    CHECK(drawn_is(run_of(parts, U"cd"), 0, 20));
    CHECK(drawn_is(run_of(parts, U"ef"), 0, 14));
    // Text with no inset keeps nothing about its lines.
    Page const plain = lay_out("<u>abcd</u>");
    CHECK(run_of(plain, U"abcd") && !run_of(plain, U"abcd")->decor);
}

// How much of the decorated text of a page is left without its line.
float skipped(std::string const& body)
{
    Page const page = lay_out(body);
    float sum = 0;
    for (layout::TextRun const* const run : page.runs) {
        if (run->decor) {
            for (layout::RunDecor::Stretch const& skip : run->decor->skips)
                sum += skip.to - skip.from;
        }
    }
    return sum;
}

void test_skip_spaces()
{
    CHECK(near(skipped("<pre style='font: inherit; margin: 0; text-decoration: underline'>  ab cd </pre>"), 30));
    CHECK(near(skipped("<pre style='font: inherit; margin: 0; text-decoration: underline; text-decoration-skip-spaces: start'>  ab cd </pre>"), 20));
    CHECK(near(skipped("<pre style='font: inherit; margin: 0; text-decoration: underline; text-decoration-skip-spaces: all'>  ab cd </pre>"), 40));
    CHECK(near(skipped("<pre style='font: inherit; margin: 0; text-decoration: underline; text-decoration-skip-spaces: none'>  ab cd </pre>"), 0));
    // A blank to fill in keeps its line; no-break spaces beside other spaces do not.
    CHECK(near(skipped("<p>Name: <u>&nbsp;&nbsp;&nbsp;&nbsp;</u>"), 0));
    CHECK(near(skipped("<p><u>ab&nbsp;&#x3000;</u>"), 20));
    // Text that wears no decoration is not looked at.
    CHECK(near(skipped("<pre>  ab </pre>"), 0));
}

void test_emphasis()
{
    Page const page = lay_out("<p style='text-emphasis: \"x\"'>ab, c</p>");
    std::vector<float> marks;
    layout::TextRun const* text = nullptr;
    for (layout::TextRun const* const run : page.runs) {
        if (run->text == U"x")
            marks.push_back(run->x + run->width / 2);
        else if (run->text == U"ab,")
            text = run;
    }
    // One over the middle of each letter, none over the comma or the space.
    CHECK(marks.size() == 3);
    CHECK(marks.size() == 3 && near(marks[0], 5) && near(marks[1], 15) && near(marks[2], 45));
    layout::TextRun const* const mark = run_of(page, U"x");
    CHECK(text && mark && mark->baseline_y < text->baseline_y && near(mark->style->font_size, 8));
}

void test_ruby()
{
    Page const page = lay_out("<ruby>abcd<rt>xy</rt></ruby>");
    layout::TextRun const* const base = run_of(page, U"abcd");
    layout::TextRun const* const note = run_of(page, U"xy");
    CHECK(base && note && note->baseline_y < base->baseline_y);
    // Half the size, and inside the base's room.
    CHECK(note && near(note->style->font_size, 8) && note->x >= base->x && note->x + note->width <= base->x + base->width + 0.05f);
}

void test_nowrap_is_one_piece()
{
    // The narrowest a box can be holds the whole of a line that never breaks.
    std::function<layout::Fragment const*(layout::Fragment const&)> const box_of = [&](layout::Fragment const& at) -> layout::Fragment const* {
        if (at.element && at.element->is_html("section"))
            return &at;
        for (layout::Fragment const& child : at.children) {
            if (layout::Fragment const* const found = box_of(child))
                return found;
        }
        return nullptr;
    };
    auto const width_of = [&](std::string const& body) {
        Page const page = lay_out(body);
        layout::Fragment const* const box = box_of(page.result.root);
        return box ? box->width : -1.0f;
    };
    CHECK(near(width_of("<section style='width: min-content; white-space: nowrap'>ab cde <b>fg</b> h</section>"), 110));
    CHECK(near(width_of("<section style='width: min-content'>ab cde <b>fg</b> h</section>"), 30));
    CHECK(near(width_of("<section style='width: min-content'>ab<b>cde</b> h</section>"), 50));
    CHECK(near(width_of("<section style='width: min-content; white-space: nowrap'>ab<br>cde f</section>"), 50));
}

void test_selection()
{
    Page page = lay_out("<style>p::selection { color: green; background: yellow; text-decoration: line-through }</style>"
                        "<p><u>abcdef</u><p id=b>gh");
    dom::Element* const underlined = first_of(*page.document, "u");
    CHECK(underlined != nullptr);
    if (!underlined)
        return;
    dom::Node const* const text = underlined->children().front();
    css::StyleSet const set(css::collect_stylesheets(*page.document, nullptr, {}), {}, nullptr);
    auto const asked = [&](dom::Element const& element) { return css::resolve_selection_style(element, set, page.styles); };
    // The ends may come in either order, and nothing is selected between
    // two that are one.
    CHECK(!layout::style_selection(page.result, { text, 2 }, { text, 2 }, asked));
    CHECK(layout::style_selection(page.result, { text, 4 }, { text, 2 }, asked));
    page.runs.clear();
    gather(page.result.root, page.runs);
    layout::TextRun const* const before = run_of(page, U"ab");
    layout::TextRun const* const within = run_of(page, U"cd");
    layout::TextRun const* const after = run_of(page, U"ef");
    CHECK(before && within && after && run_of(page, U"gh"));
    if (!before || !within || !after)
        return;
    CHECK(near(within->x, before->x + 20) && near(after->x, before->x + 40) && within->source_from == 2);
    CHECK(within->style->color == Color::rgb(0, 128, 0) && within->decor && within->decor->behind == Color::rgb(255, 255, 0));
    CHECK(!(after->style->color == within->style->color));
    // Its own underline in the highlight's color, and the highlight's line.
    std::vector<css::Decoration> const lines = within->style->all_decorations();
    CHECK(lines.size() == 2 && lines[0].lines == css::DecorationLine::Underline && lines[0].color == Color::rgb(0, 128, 0)
        && lines[1].lines == css::DecorationLine::LineThrough);
    // A page that says nothing about its selection is left alone.
    Page silent = lay_out("<p>abcd</p>");
    dom::Node const* const words = first_of(*silent.document, "p")->children().front();
    css::StyleSet const plain(css::collect_stylesheets(*silent.document, nullptr, {}), {}, nullptr);
    CHECK(!layout::style_selection(silent.result, { words, 0 }, { words, 4 },
        [&](dom::Element const& element) { return css::resolve_selection_style(element, plain, silent.styles); }));
}

}

int main()
{
    text::FontManager::instance().set_system_fonts(false);
    test_inset();
    test_skip_spaces();
    test_emphasis();
    test_ruby();
    test_nowrap_is_one_piece();
    test_selection();
    return sashfold::test::report("text decoration");
}
