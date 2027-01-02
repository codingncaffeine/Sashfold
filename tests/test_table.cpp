#include "Test.h"

#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "layout/TableStructure.h"
#include "layout/TableWidths.h"
#include "text/FontManager.h"

#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Tables: the structure a table's children make (rows, cells, spans, the
// anonymous rows and cells around loose content), the column width
// algorithm on plain numbers, and whole pages — automatic widths, gutters
// and padding, spans, vertical alignment, captions and the header/footer
// order, presentational attributes, an anonymous table around loose cells,
// and an inline-table on a line. Sashfold Mono at 16px advances 10 px per
// glyph and lines are 20 px tall.

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document;
    css::StyleMap styles;
    layout::LayoutResult result;
};

Page lay_out(std::string_view html)
{
    Page page;
    page.document = html::parse_document(html);
    page.styles = css::resolve_styles(*page.document);
    page.result = layout::layout_document(*page.document, page.styles, 800);
    return page;
}

layout::Fragment const* find_box(layout::Fragment const& fragment, std::string_view id)
{
    if (fragment.element && fragment.style) {
        if (dom::Attr const* attribute = fragment.element->find_attribute("id");
            attribute && attribute->value == id)
            return &fragment;
    }
    for (layout::Fragment const& child : fragment.children) {
        if (layout::Fragment const* found = find_box(child, id))
            return found;
    }
    return nullptr;
}

layout::TextRun const* find_run(layout::Fragment const& fragment, std::u32string_view text)
{
    for (layout::TextRun const& run : fragment.runs) {
        if (run.text == text)
            return &run;
    }
    for (layout::Fragment const& child : fragment.children) {
        if (layout::TextRun const* found = find_run(child, text))
            return found;
    }
    return nullptr;
}

dom::Element const* find_element(dom::Node const& node, std::string_view id)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (dom::Attr const* attribute = element.find_attribute("id"); attribute && attribute->value == id)
            return &element;
    }
    for (dom::Node const* child : node.children()) {
        if (dom::Element const* found = find_element(*child, id))
            return found;
    }
    return nullptr;
}

constexpr std::string_view head = R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  td { padding: 0 }
</style></head><body>)HTML";

std::string page_with(std::string_view body)
{
    return std::string(head) + std::string(body) + "</body></html>";
}

bool near(float actual, float expected)
{
    return std::fabs(actual - expected) < 0.01f;
}

} // namespace

int main()
{
    using namespace layout::table;
    text::FontManager::instance().set_system_fonts(false);

    // --- Column widths on plain numbers -------------------------------------------
    {
        WidthInput input;
        input.columns = { { 10, 50, std::nullopt, std::nullopt }, { 20, 20, std::nullopt, std::nullopt } };
        input.available = 100;
        WidthResult result = compute_widths(input);
        CHECK(near(result.width, 70) && near(result.columns[0], 50) && near(result.columns[1], 20));
        CHECK(near(result.min, 30) && near(result.max, 70));
        // Less room than the maximum: the columns share it between their measures.
        input.available = 40;
        result = compute_widths(input);
        CHECK(near(result.width, 40) && near(result.columns[0], 20) && near(result.columns[1], 20));
        // A written width: the extra goes out in proportion to the maximums.
        input.width = 100;
        result = compute_widths(input);
        CHECK(near(result.width, 100));
        CHECK(near(result.columns[0], 50 + 30.0f * 50 / 70) && near(result.columns[1], 20 + 30.0f * 20 / 70));
        // A fixed column holds its width; the other takes the rest.
        input.columns[0].fixed = 30;
        result = compute_widths(input);
        CHECK(near(result.columns[0], 30) && near(result.columns[1], 70));
        // A spanning cell widens the columns it spans.
        input = WidthInput {};
        input.columns = { { 10, 10, std::nullopt, std::nullopt }, { 10, 10, std::nullopt, std::nullopt } };
        input.spans = { { 0, 2, 60, 60, std::nullopt, std::nullopt } };
        input.available = 800;
        result = compute_widths(input);
        CHECK(near(result.width, 60) && near(result.columns[0], 30) && near(result.columns[1], 30));
        // Gutters and edges count in the table's width; the spanning cell's
        // 60 covers the gutter between its columns.
        input.spacing = 4;
        input.edges = 2;
        result = compute_widths(input);
        CHECK(near(result.width, 60 + 8 + 2) && near(result.columns[0], 28));
        // Fixed layout: the first row's widths hold, the rest share equally.
        input = WidthInput {};
        input.columns = { { 50, 200, 40, std::nullopt }, { 50, 200, std::nullopt, std::nullopt },
            { 50, 200, std::nullopt, std::nullopt } };
        input.width = 100;
        input.fixed_layout = true;
        result = compute_widths(input);
        CHECK(near(result.columns[0], 40) && near(result.columns[1], 30) && near(result.columns[2], 30));
    }

    // --- The structure: spans, groups, and the anonymous boxes -----------------------
    {
        Page const page = lay_out(page_with(R"(<table id="t"><thead><tr><td>h</td></tr></thead><tr><td>1</td><td>2</td></tr><tr><td colspan="2">3</td></tr></table>
<div id="u" style="display:table"><div style="display:table-row">loose<div style="display:table-cell">x</div></div><div style="display:table-cell">cell</div>text</div>)"));
        dom::Element const* t = find_element(*page.document, "t");
        dom::Element const* u = find_element(*page.document, "u");
        if (CHECK(t && u)) {
            auto const style_of = [&](dom::Element const& element) -> css::ComputedStyle const* {
                auto const it = page.styles.find(&element);
                return it == page.styles.end() ? nullptr : &it->second;
            };
            std::vector<dom::Node const*> const t_children(t->children().begin(), t->children().end());
            Structure const s = build_structure(t_children, *style_of(*t), style_of);
            CHECK_EQ(s.groups.size(), std::size_t(2));
            CHECK(s.groups[0].kind == RowGroup::Kind::Header);
            CHECK_EQ(s.rows.size(), std::size_t(3));
            CHECK_EQ(s.column_count, 2);
            CHECK_EQ(s.cells.size(), std::size_t(4));
            CHECK_EQ(s.cells[3].column_span, 2);
            CHECK_EQ(s.cell_at(2, 1), 3);
            CHECK_EQ(s.cell_at(0, 1), -1);
            std::vector<dom::Node const*> const u_children(u->children().begin(), u->children().end());
            Structure const a = build_structure(u_children, *style_of(*u), style_of);
            // "loose" and "x" in the row; then a row of its own around the
            // cell and the text, the text in an anonymous cell.
            CHECK_EQ(a.rows.size(), std::size_t(2));
            CHECK_EQ(a.rows[0].cells.size(), std::size_t(2));
            CHECK(a.cells[a.rows[0].cells[0]].anonymous());
            CHECK_EQ(a.cells[a.rows[0].cells[0]].nodes.size(), std::size_t(1));
            CHECK(!a.cells[a.rows[0].cells[1]].anonymous());
            CHECK(a.rows[1].element == nullptr);
            CHECK_EQ(a.rows[1].cells.size(), std::size_t(2));
            CHECK(a.cells[a.rows[1].cells[1]].anonymous());
        }
    }

    // --- Automatic widths from the content -------------------------------------------
    {
        Page const page = lay_out(page_with(R"(<table id="t" style="border-spacing:0"><tr><td id="a">aa</td><td id="b">bbbb</td></tr><tr><td id="c">c</td><td id="d">dd</td></tr></table>)"));
        layout::Fragment const* t = find_box(page.result.root, "t");
        layout::Fragment const* a = find_box(page.result.root, "a");
        layout::Fragment const* b = find_box(page.result.root, "b");
        layout::Fragment const* c = find_box(page.result.root, "c");
        layout::Fragment const* d = find_box(page.result.root, "d");
        if (CHECK(t && a && b && c && d)) {
            CHECK(near(t->width, 60) && near(t->height, 40));
            CHECK(near(a->x, 0) && near(a->y, 0) && near(a->width, 20) && near(a->height, 20));
            CHECK(near(b->x, 20) && near(b->width, 40));
            CHECK(near(c->x, 0) && near(c->y, 20) && near(c->width, 20));
            CHECK(near(d->x, 20) && near(d->y, 20) && near(d->width, 40));
        }
    }

    // --- Gutters, padding, a written width ---------------------------------------------
    {
        Page const page = lay_out(page_with(R"(<table id="t" style="border-spacing:4px; width:200px"><tr><td id="e" style="padding:2px">e</td><td id="f" style="padding:2px">f</td></tr></table>)"));
        layout::Fragment const* t = find_box(page.result.root, "t");
        layout::Fragment const* e = find_box(page.result.root, "e");
        layout::Fragment const* f = find_box(page.result.root, "f");
        layout::TextRun const* run = find_run(page.result.root, U"e");
        if (CHECK(t && e && f && run)) {
            CHECK(near(t->width, 200) && near(t->height, 32));
            CHECK(near(e->x, 4) && near(e->y, 4) && near(e->width, 94) && near(e->height, 24));
            CHECK(near(f->x, 102) && near(f->width, 94));
            CHECK(near(run->x, 6));
        }
    }

    // --- colspan and rowspan ------------------------------------------------------------
    {
        Page const page = lay_out(page_with(R"(<table id="t" style="border-spacing:0"><tr><td id="g" colspan="2">gggggg</td><td id="h" rowspan="2">h</td></tr><tr><td id="i">i</td><td id="j">j</td></tr></table>)"));
        layout::Fragment const* g = find_box(page.result.root, "g");
        layout::Fragment const* h = find_box(page.result.root, "h");
        layout::Fragment const* i = find_box(page.result.root, "i");
        layout::Fragment const* j = find_box(page.result.root, "j");
        layout::Fragment const* t = find_box(page.result.root, "t");
        if (CHECK(g && h && i && j && t)) {
            CHECK(near(t->width, 70));
            CHECK(near(g->x, 0) && near(g->width, 60) && near(g->height, 20));
            CHECK(near(h->x, 60) && near(h->width, 10) && near(h->height, 40));
            CHECK(near(i->x, 0) && near(i->y, 20) && near(i->width, 30));
            CHECK(near(j->x, 30) && near(j->y, 20) && near(j->width, 30));
        }
    }

    // --- Vertical alignment: the row group's middle, and a bottom --------------------
    {
        Page const page = lay_out(page_with(R"(<table id="t" style="border-spacing:0"><tr><td id="k">k<br>k<br>k</td><td id="l">l</td><td id="m" style="vertical-align: bottom">m</td><td id="n" style="vertical-align: top">n</td></tr></table>)"));
        layout::Fragment const* l = find_box(page.result.root, "l");
        layout::TextRun const* k = find_run(page.result.root, U"k");
        layout::TextRun const* run_l = find_run(page.result.root, U"l");
        layout::TextRun const* run_m = find_run(page.result.root, U"m");
        layout::TextRun const* run_n = find_run(page.result.root, U"n");
        if (CHECK(l && k && run_l && run_m && run_n)) {
            CHECK(near(l->height, 60));
            CHECK(near(run_l->baseline_y - k->baseline_y, 20));
            CHECK(near(run_m->baseline_y - k->baseline_y, 40));
            CHECK(near(run_n->baseline_y - k->baseline_y, 0));
        }
    }
    {
        // §17.5.3: a written height is a floor for the ROW, not a size for
        // the cell's own box — the row settles at 60 and one line of content
        // is then aligned inside it. Sized as the box, the content would
        // fill the cell and every alignment would look like `top`.
        Page const page = lay_out(page_with(
            R"(<table id="t" style="border-spacing:0"><tr><td id="p" style="height:60px; vertical-align: top">p</td><td id="q" style="height:60px; vertical-align: middle">q</td><td id="r" style="height:60px; vertical-align: bottom">r</td><td id="s" style="min-height:60px; vertical-align: bottom">s</td></tr></table>)"));
        layout::Fragment const* p_box = find_box(page.result.root, "p");
        layout::TextRun const* p = find_run(page.result.root, U"p");
        layout::TextRun const* q = find_run(page.result.root, U"q");
        layout::TextRun const* r = find_run(page.result.root, U"r");
        layout::TextRun const* s = find_run(page.result.root, U"s");
        if (CHECK(p_box && p && q && r && s)) {
            CHECK(near(p_box->height, 60)); // the row still takes the written height
            CHECK(near(q->baseline_y - p->baseline_y, 20)); // (60 − 20) / 2
            CHECK(near(r->baseline_y - p->baseline_y, 40)); // 60 − 20
            CHECK(near(s->baseline_y - p->baseline_y, 40)); // a written minimum is a floor too
        }
    }

    // --- Captions, and the header and footer groups in their places -------------------
    {
        Page const page = lay_out(page_with(R"(<table id="t" style="border-spacing:0"><caption id="cap" style="margin:0">Cap</caption><tfoot><tr><td id="foot">foot</td></tr></tfoot><tbody><tr><td id="body">body</td></tr></tbody><thead><tr><td id="head">head</td></tr></thead></table>)"));
        layout::Fragment const* t = find_box(page.result.root, "t");
        layout::Fragment const* cap = find_box(page.result.root, "cap");
        layout::Fragment const* head_cell = find_box(page.result.root, "head");
        layout::Fragment const* body_cell = find_box(page.result.root, "body");
        layout::Fragment const* foot_cell = find_box(page.result.root, "foot");
        layout::TextRun const* cap_run = find_run(page.result.root, U"Cap");
        if (CHECK(t && cap && head_cell && body_cell && foot_cell && cap_run)) {
            CHECK(near(cap->y, 0) && near(cap->width, 40) && near(cap->height, 20));
            CHECK(near(cap_run->x, 5));
            CHECK(near(t->y, 20) && near(t->height, 60));
            CHECK(near(head_cell->y, 20) && near(body_cell->y, 40) && near(foot_cell->y, 60));
        }
    }

    // --- Presentational attributes, and a table around loose cells --------------------
    {
        Page const page = lay_out(page_with(R"(<div id="wrap" style="width:300px"><div id="m" style="display:table-cell">mm</div><div id="n" style="display:table-cell">nn</div></div>
<table id="t" cellpadding="3" cellspacing="0" border="1" width="100"><tr><td id="o">o</td></tr></table>)"));
        layout::Fragment const* m = find_box(page.result.root, "m");
        layout::Fragment const* n = find_box(page.result.root, "n");
        layout::Fragment const* wrap = find_box(page.result.root, "wrap");
        layout::Fragment const* t = find_box(page.result.root, "t");
        layout::Fragment const* o = find_box(page.result.root, "o");
        layout::TextRun const* run = find_run(page.result.root, U"o");
        if (CHECK(m && n && wrap && t && o && run)) {
            CHECK(near(m->x, 0) && near(m->y, 0) && near(m->width, 20));
            CHECK(near(n->x, 20) && near(n->width, 20));
            CHECK(near(wrap->height, 20));
            // border=1 puts a 1px border on the table and its cells;
            // cellpadding=3 loses to the page's own td { padding: 0 }.
            CHECK(near(t->y, 20) && near(t->width, 100) && near(t->height, 24));
            CHECK(near(o->x, 1) && near(o->width, 98) && near(o->height, 22));
            CHECK(near(run->x, 2));
        }
    }

    // --- An inline-table on a line --------------------------------------------------------
    {
        Page const page = lay_out(page_with(R"(<p id="p">a <span id="it" style="display:inline-table; border-spacing:0"><span style="display:table-cell">xy</span></span> b</p>)"));
        layout::Fragment const* it = find_box(page.result.root, "it");
        layout::TextRun const* a = find_run(page.result.root, U"a");
        layout::TextRun const* b = find_run(page.result.root, U"b");
        layout::TextRun const* xy = find_run(page.result.root, U"xy");
        if (CHECK(it && a && b && xy)) {
            CHECK(near(a->x, 0));
            CHECK(near(it->x, 20) && near(it->width, 20) && near(it->height, 20));
            CHECK(near(xy->x, 20));
            CHECK(near(b->x, 50));
        }
    }

    // --- The collapsing border model ------------------------------------------------------
    {
        // Two cells with 2px borders all round, collapsing: every line is
        // 2px and each box keeps half of it, so the table is 2 + 20 + 2 +
        // 20 + 2 wide — the shared line is there once, not twice.
        Page const page = lay_out(page_with(R"(<table id="t" style="border-collapse:collapse; border:2px solid #000"><tr><td id="a" style="border:2px solid #000">x</td><td id="b" style="border:2px solid #000">y</td></tr></table>)"));
        layout::Fragment const* t = find_box(page.result.root, "t");
        layout::Fragment const* a = find_box(page.result.root, "a");
        layout::Fragment const* b = find_box(page.result.root, "b");
        if (CHECK(t && a && b)) {
            CHECK(near(t->width, 26));
            CHECK(near(t->height, 24));
            // The table box keeps the outer half of its own line.
            CHECK(near(t->style->border_left.width, 1));
            CHECK(near(t->style->border_top.width, 1));
            // Each cell keeps half of every line it touches, and the two
            // cells meet with nothing between them.
            CHECK(near(a->x, 1) && near(a->width, 12));
            CHECK(near(b->x, 13) && near(b->width, 12));
            CHECK(near(a->style->border_left.width, 1));
            CHECK(near(a->style->border_right.width, 1));
            CHECK(near(b->style->border_left.width, 1));
        }
    }
    {
        // The widest border wins the line, whoever offered it; a hidden
        // one takes the line away whatever else is there.
        Page const page = lay_out(page_with(R"(<table id="t" style="border-collapse:collapse; border:2px solid #000"><tr><td id="a" style="border:2px solid #000">x</td><td id="b" style="border:8px solid #000">y</td><td id="c" style="border:hidden">z</td></tr></table>)"));
        layout::Fragment const* a = find_box(page.result.root, "a");
        layout::Fragment const* b = find_box(page.result.root, "b");
        layout::Fragment const* c = find_box(page.result.root, "c");
        if (CHECK(a && b && c)) {
            // a's right edge is b's 8px line: four pixels each side.
            CHECK(near(a->style->border_right.width, 4));
            CHECK(near(b->style->border_left.width, 4));
            CHECK(near(b->style->border_top.width, 4));
            // b's right edge meets c's hidden border: nothing is drawn.
            CHECK(near(b->style->border_right.width, 0));
            CHECK(near(c->style->border_left.width, 0));
            CHECK(near(c->style->border_top.width, 0));
        }
    }
    {
        // Equal widths go to the box that comes first in §17.6.2.1's
        // list: the cell before the row before the table.
        Page const page = lay_out(page_with(R"(<table id="t" style="border-collapse:collapse; border:4px solid #000"><tr style="border:4px solid #00f"><td id="a" style="border:4px solid #0f0">x</td></tr></table>)"));
        layout::Fragment const* a = find_box(page.result.root, "a");
        if (CHECK(a)) {
            CHECK(near(a->style->border_top.width, 2));
            CHECK(a->style->border_top.color == Color::rgb(0, 255, 0));
            CHECK(a->style->border_left.color == Color::rgb(0, 255, 0));
        }
    }
    {
        // Rows with no cells make a grid of rows and no columns: there is
        // no segment on any line, and the edges read as none.
        Page const page = lay_out(page_with(R"(<table id="t" style="border-collapse:collapse; border:4px solid #000"><tr><td style="display:none">x</td></tr><tr></tr></table>)"));
        CHECK(find_box(page.result.root, "t") != nullptr);
    }
    {
        // The separated model is untouched: each box keeps its own border
        // whole, and the table's padding and gutters stand.
        Page const page = lay_out(page_with(R"(<table id="t" style="border-collapse:separate; border-spacing:0; border:2px solid #000"><tr><td id="a" style="border:2px solid #000">x</td><td id="b" style="border:2px solid #000">y</td></tr></table>)"));
        layout::Fragment const* t = find_box(page.result.root, "t");
        layout::Fragment const* a = find_box(page.result.root, "a");
        if (CHECK(t && a)) {
            CHECK(near(t->width, 32));
            CHECK(near(t->style->border_left.width, 2));
            CHECK(near(a->style->border_left.width, 2));
        }
    }

    // --- Columns that run from the right ---------------------------------------
    {
        // Three 60px columns, no spacing and no borders: the table is 180
        // across, and its own direction settles which end column one is at.
        Page const page = lay_out(page_with(R"(
<table id="t1" dir="rtl" style="border-collapse: collapse; table-layout: fixed; width: 180px">
  <colgroup><col id="g1" span="2" style="background: red"><col id="g2" style="background: blue"></colgroup>
  <tr><td id="a1">a</td><td id="b1">b</td><td id="c1" colspan="1">c</td></tr></table>
<table id="t2" style="border-collapse: collapse; table-layout: fixed; width: 180px">
  <tr><td id="a2">a</td><td id="b2">b</td><td id="c2">c</td></tr></table>
<table id="t3" dir="rtl" style="border-collapse: collapse; table-layout: fixed; width: 180px">
  <tr><td id="a3" colspan="2">a</td><td id="b3">b</td></tr></table>)"));
        // A column's background fragment carries no style, so find_box
        // steps over it: this one asks for the element alone.
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> const painted
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            dom::Attr const* const attribute = f.element ? f.element->find_attribute("id") : nullptr;
            if (attribute && attribute->value == id)
                return &f;
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* const found = painted(child, id))
                    return found;
            }
            return nullptr;
        };
        auto const at = [&](std::string_view id, float x, float width) {
            layout::Fragment const* const box = painted(page.result.root, id);
            if (CHECK(box != nullptr))
                CHECK(near(box->x, x) && near(box->width, width));
        };
        at("a1", 120, 60); // column one is the rightmost
        at("b1", 60, 60);
        at("c1", 0, 60);
        at("a2", 0, 60); // and left to right is where it was
        at("b2", 60, 60);
        at("c2", 120, 60);
        // A spanning cell keeps its columns together: a covers one and two,
        // which are the right-hand 120 of the table.
        at("a3", 60, 120);
        at("b3", 0, 60);
        // A col's background is painted per column, so the first fragment
        // of a col spanning two is the rightmost of the two.
        at("g1", 120, 60);
        at("g2", 0, 60);
    }

    // --- What is absolutely positioned in a cell --------------------------------
    {
        // With no offsets it stands where it would have been in its cell, once
        // the cell is in its row and its content is aligned there.
        Page const page = lay_out(page_with(R"(
<style>table { border-collapse: collapse } i { position: absolute; width: 5px; height: 5px }</style>
<table><tr style="height: 30px"><td>a</td><td>b</td></tr>
<tr><td style="height: 60px; vertical-align: middle">bb<i id="middle"></i></td><td style="vertical-align: bottom">cc<i id="low"></i></td></tr>
<tr><td><table><tr style="height: 25px"><td>z</td></tr><tr><td>in<i id="inner"></i></td></tr></table></td></tr>
<tr><i id="loose"></i></tr></table>
<div style="columns: 2; column-gap: 0; width: 200px; height: 50px; column-fill: auto"><table>
<tr style="height: 30px; break-inside: avoid"><td style="vertical-align: top">a<i id="first"></i></td></tr>
<tr style="height: 30px; break-inside: avoid"><td style="vertical-align: top">a<i id="second"></i></td></tr></table></div>
<div style="columns: 2; column-gap: 0; width: 200px; height: 50px; column-fill: auto">
<div style="height: 30px; break-inside: avoid">a<i id="first-plain"></i></div>
<div style="height: 30px; break-inside: avoid">a<i id="second-plain"></i></div></div>)"));
        auto const at = [&](std::string_view id, float x, float y) {
            layout::Fragment const* const box = find_box(page.result.root, id);
            if (CHECK(box != nullptr)) {
                CHECK_EQ(box->x, x);
                CHECK_EQ(box->y, y);
            }
        };
        at("middle", 20, 50);
        at("low", 40, 70);
        at("inner", 20, 115);
        // Rows that break into columns have it where blocks that do have it.
        layout::Fragment const* const first = find_box(page.result.root, "first");
        layout::Fragment const* const second = find_box(page.result.root, "second");
        layout::Fragment const* const first_plain = find_box(page.result.root, "first-plain");
        layout::Fragment const* const second_plain = find_box(page.result.root, "second-plain");
        if (CHECK(first && second && first_plain && second_plain)) {
            CHECK_EQ(first_plain->y - first->y, 50.0f);
            CHECK_EQ(second->x - first->x, second_plain->x - first_plain->x);
            CHECK_EQ(second->y - first->y, second_plain->y - first_plain->y);
        }
    }

    // --- Overflow applies to a row only when it is no longer one ----------------
    {
        Page const page = lay_out(page_with(R"(
<style>tr { overflow: hidden } .gone { width: 0; height: 0 }</style>
<table style="border-collapse: collapse"><tr id="row" style="height: 30px"><td>a</td></tr>
<tr id="block" class="gone" style="display: block; position: absolute"><td>hidden</td></tr>
<tr id="positioned" class="gone" style="position: absolute"><td>hidden</td></tr>
<tr id="floating" class="gone" style="float: left"><td>hidden</td></tr>
<tr id="again" style="display: block; display: table-row"><td id="cell">b</td></tr></table>)"));
        auto const applies = [&](std::string_view id) {
            dom::Element const* const element = find_element(*page.document, id);
            return element && page.styles.at(element).overflow_applies;
        };
        CHECK(!applies("row"));
        CHECK(applies("block"));
        CHECK(applies("positioned"));
        CHECK(applies("floating"));
        CHECK(!applies("again"));
        CHECK(applies("cell"));
        layout::Fragment const* const block = find_box(page.result.root, "block");
        if (CHECK(block != nullptr)) {
            CHECK_EQ(block->y, 30.0f);
            CHECK_EQ(block->width, 0.0f);
            CHECK_EQ(block->height, 0.0f);
        }
    }

    return sashfold::test::report("table");
}
