#include "Test.h"

#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "paint/Painter.h"
#include "text/Face.h"
#include "text/FontManager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// Layout through a TrueType face equals layout through the built-in face
// when that face is Sashfold Mono itself, read from the fixture: every run
// lands at the same place with the same width, the same words break, and
// the page is as tall — the proportional path measuring glyph by glyph
// agrees with the fixed-pitch shortcut. A paragraph asking for sans-serif
// gets a proportional face when the machine has one.

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document;
    css::StyleMap styles;
    layout::LayoutResult result;
};

Page lay_out(std::string_view html, float width)
{
    Page page;
    page.document = html::parse_document(html);
    page.styles = css::resolve_styles(*page.document);
    page.result = layout::layout_document(*page.document, page.styles, width);
    return page;
}

layout::Fragment const* find(layout::Fragment const& box, std::string_view id)
{
    if (box.element) {
        if (dom::Attr const* const attribute = box.element->find_attribute("id"); attribute && attribute->value == id)
            return &box;
    }
    for (layout::Fragment const& child : box.children) {
        if (layout::Fragment const* const found = find(child, id))
            return found;
    }
    return nullptr;
}

void collect(layout::Fragment const& fragment, std::vector<layout::TextRun const*>& runs)
{
    for (layout::TextRun const& run : fragment.runs)
        runs.push_back(&run);
    for (layout::Fragment const& child : fragment.children)
        collect(child, runs);
}

constexpr std::string_view page_html = R"(<!doctype html>
<html><head><style>
  body { font-family: "Sashfold Mono"; font-size: 16px; margin: 8px; line-height: 20px }
  h1 { font-size: 32px }
  .narrow { width: 100px; overflow-wrap: anywhere }
  .sans { font-family: sans-serif }
</style></head><body>
<h1>Heading text here</h1>
<p>The quick brown fox jumps over the lazy dog, again and again and again, until the line wraps twice or more.</p>
<p class="narrow">Supercalifragilisticexpialidocious</p>
<pre>code  block   kept</pre>
<ul><li>one item</li><li>two items</li></ul>
<p class="sans">Sans paragraph</p>
</body></html>)";

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::cerr << "usage: test_layout <SashfoldMono.ttf>\n";
        return 2;
    }
    text::FontManager& manager = text::FontManager::instance();
    text::Face const& builtin = text::builtin_face();

    manager.set_system_fonts(false);
    Page const by_builtin = lay_out(page_html, 400);
    std::vector<layout::TextRun const*> builtin_runs;
    collect(by_builtin.result.root, builtin_runs);
    CHECK(builtin_runs.size() > 20);
    for (layout::TextRun const* run : builtin_runs) {
        CHECK(run->fonts != nullptr);
        CHECK(run->fonts && &run->fonts->primary() == &builtin);
        CHECK(run->width > 0);
        CHECK(run->width == run->fonts->measure(run->text, run->style->font_size));
    }

    manager.set_system_fonts(true);
    manager.add_font_file(argv[1]);
    Page const by_truetype = lay_out(page_html, 400);
    std::vector<layout::TextRun const*> truetype_runs;
    collect(by_truetype.result.root, truetype_runs);
    CHECK_EQ(truetype_runs.size(), builtin_runs.size());
    CHECK_EQ(by_truetype.result.page_height, by_builtin.result.page_height);

    int compared = 0;
    int emergency_pieces = 0;
    std::size_t const count = std::min(truetype_runs.size(), builtin_runs.size());
    for (std::size_t i = 0; i < count; ++i) {
        layout::TextRun const& a = *builtin_runs[i];
        layout::TextRun const& b = *truetype_runs[i];
        // The sans paragraph is checked below: by what it asked for, since on
        // a machine with no fonts at all it lands on the built-in face, which
        // is named Sashfold Mono too.
        bool const asked_for_mono = b.style && b.style->font_family && !b.style->font_family->empty()
            && b.style->font_family->front() == "Sashfold Mono";
        if (!b.fonts || !asked_for_mono)
            continue;
        ++compared;
        CHECK(&b.fonts->primary() != &builtin); // the TrueType face, not the shortcut
        CHECK(b.text == a.text);
        CHECK_EQ(b.x, a.x);
        CHECK_EQ(b.baseline_y, a.baseline_y);
        CHECK_EQ(b.width, a.width);
        if (a.text.size() == 10 && a.text[0] == U'S')
            ++emergency_pieces; // "Supercalif": a 100 px box holds ten 10 px glyphs
    }
    CHECK(compared > 20);
    CHECK_EQ(emergency_pieces, 1);

    // The sans paragraph: a proportional face when there is one; the
    // built-in face otherwise, with the same geometry as before.
    layout::TextRun const* sans = nullptr;
    for (layout::TextRun const* run : truetype_runs) {
        if (run->text == U"paragraph")
            sans = run;
    }
    if (CHECK(sans != nullptr) && sans->fonts) {
        text::Face const& face = sans->fonts->primary();
        bool const machine_has_sans
            = &manager.resolve(text::FontRequest { { "sans-serif" }, 400, false }).primary() != &builtin;
        CHECK_EQ(&face != &builtin, machine_has_sans);
        if (machine_has_sans) {
            CHECK(!face.is_monospace());
            std::cout << "  sans-serif -> " << face.family() << ", 'paragraph' is " << sans->width
                      << " px wide against " << 9 * 10 << " in the built-in face\n";
        }
        CHECK(sans->width == sans->fonts->measure(sans->text, sans->style->font_size));
    }

    // --- The root's margins collapse with nothing: its box starts below its
    // top margin, its body's margin stays inside it, and the page runs on
    // past its bottom margin ---
    {
        manager.set_system_fonts(false);
        Page const margined = lay_out(
            "<!doctype html><style>html { margin: 50px 0 30px; height: 100px } body { margin: 8px }</style><div>x</div>", 400);
        CHECK_EQ(margined.result.root.y, 50.0f);
        CHECK_EQ(margined.result.page_height, 180.0f);
        layout::Fragment const* body = nullptr;
        for (layout::Fragment const& child : margined.result.root.children) {
            if (child.element && child.element->is_html("body"))
                body = &child;
        }
        if (CHECK(body != nullptr))
            CHECK_EQ(body->y, 58.0f);
    }

    // --- Images: on the baseline inline, as blocks, sized by CSS, attributes, or themselves ---
    {
        constexpr std::string_view image_html = R"HTML(<!doctype html>
<html><head><style>
  body { font-family: "Sashfold Mono"; font-size: 16px; margin: 0; width: 200px }
  .block { display: block }
  .half { width: 50% }
</style></head><body>
<p id="p1">ab<img id="i1" src="a.png">cd</p>
<p id="p2"><img id="i2" src="a.png" width="40" height="10"></p>
<p id="p3"><img id="i3" class="block" src="a.png"></p>
<p id="p4"><img id="i4" class="half" src="a.png"></p>
<p id="p5"><img id="i5" src="missing.png" alt="gone"></p>
<p id="p6"><img id="i6" src="a.png" width="400"></p>
<p id="p7"><img id="i7" src="missing.png" width="30" height="20" alt="late"></p>
</body></html>)HTML";
        manager.set_system_fonts(false);
        Page page;
        page.document = html::parse_document(image_html);
        page.styles = css::resolve_styles(*page.document);
        auto const picture = std::make_shared<Bitmap const>(Bitmap(20, 30, Color::rgb(255, 0, 0)));
        layout::ImageMap images;
        std::vector<dom::Element const*> imgs;
        std::function<void(dom::Node const&)> const gather = [&](dom::Node const& node) {
            if (node.is_element()) {
                auto const& element = static_cast<dom::Element const&>(node);
                if (element.is_html("img")) {
                    imgs.push_back(&element);
                    if (dom::Attr const* src = element.find_attribute("src"); src && src->value == "a.png")
                        images.emplace(&element, layout::PageImage { picture, 1.0f });
                }
            }
            for (dom::Node const* child : node.children())
                gather(*child);
        };
        gather(*page.document);
        CHECK_EQ(imgs.size(), 7u);
        page.result = layout::layout_document(*page.document, page.styles, 200, &images);

        std::vector<layout::Fragment const*> boxes;
        std::function<void(layout::Fragment const&)> const collect_boxes = [&](layout::Fragment const& f) {
            if (f.image)
                boxes.push_back(&f);
            for (layout::Fragment const& child : f.children)
                collect_boxes(child);
        };
        collect_boxes(page.result.root);
        auto const box_of = [&](std::string_view id) -> layout::Fragment const* {
            for (layout::Fragment const* box : boxes) {
                dom::Attr const* attribute = box->element ? box->element->find_attribute("id") : nullptr;
                if (attribute && attribute->value == id)
                    return box;
            }
            return nullptr;
        };
        CHECK_EQ(boxes.size(), 6u); // every img but the one with neither picture nor size
        if (layout::Fragment const* i1 = box_of("i1"); CHECK(i1 != nullptr)) {
            CHECK_EQ(i1->width, 20.0f);
            CHECK_EQ(i1->height, 30.0f);
            CHECK_EQ(i1->x, 20.0f); // after "ab"
            CHECK(i1->image->bitmap == picture);
            // The picture sits on the baseline, which it lifted to its height.
            std::vector<layout::TextRun const*> runs;
            collect(page.result.root, runs);
            layout::TextRun const* cd = nullptr;
            for (layout::TextRun const* run : runs) {
                if (run->text == U"cd")
                    cd = run;
            }
            if (CHECK(cd != nullptr)) {
                CHECK_EQ(cd->x, 40.0f);
                CHECK_EQ(cd->baseline_y, i1->y + i1->height);
            }
        }
        if (layout::Fragment const* i2 = box_of("i2"); CHECK(i2 != nullptr)) {
            CHECK_EQ(i2->width, 40.0f);
            CHECK_EQ(i2->height, 10.0f);
        }
        if (layout::Fragment const* i3 = box_of("i3"); CHECK(i3 != nullptr)) {
            CHECK_EQ(i3->x, 0.0f);
            CHECK_EQ(i3->width, 20.0f);
            CHECK_EQ(i3->height, 30.0f);
        }
        if (layout::Fragment const* i4 = box_of("i4"); CHECK(i4 != nullptr)) {
            CHECK_EQ(i4->width, 100.0f); // 50% of 200
            CHECK_EQ(i4->height, 150.0f); // the ratio kept
        }
        CHECK(box_of("i5") == nullptr);
        if (layout::Fragment const* i6 = box_of("i6"); CHECK(i6 != nullptr)) {
            // 400 asked of a container of 200: it is as wide as it was made and
            // overflows, as in every browser; max-width is what would hold it.
            CHECK_EQ(i6->width, 400.0f);
            CHECK_EQ(i6->height, 600.0f);
        }
        if (layout::Fragment const* i7 = box_of("i7"); CHECK(i7 != nullptr)) {
            CHECK_EQ(i7->width, 30.0f); // reserved for a picture that has not arrived
            CHECK(i7->image->bitmap == nullptr);
        }
        // Alt text stands in only when nothing sizes the box.
        {
            std::vector<layout::TextRun const*> runs;
            collect(page.result.root, runs);
            bool gone = false;
            bool late = false;
            for (layout::TextRun const* run : runs) {
                gone = gone || run->text == U"[gone]";
                late = late || run->text == U"[late]";
            }
            CHECK(gone);
            CHECK(!late);
        }
        // Painting: the pictures land red where their boxes are, scaled.
        Bitmap canvas(200, static_cast<int>(page.result.page_height + 0.5f), Color::rgb(255, 255, 255));
        paint::paint_page(canvas, page.result);
        if (layout::Fragment const* i4 = box_of("i4")) {
            CHECK(canvas.pixel(static_cast<int>(i4->x) + 50, static_cast<int>(i4->y) + 75) == Color::rgb(255, 0, 0));
            CHECK(canvas.pixel(static_cast<int>(i4->x) + 99, static_cast<int>(i4->y) + 149) == Color::rgb(255, 0, 0));
            CHECK(canvas.pixel(static_cast<int>(i4->x) + 100, static_cast<int>(i4->y) + 75) == Color::rgb(255, 255, 255));
        }
        if (layout::Fragment const* i1 = box_of("i1"))
            CHECK(canvas.pixel(static_cast<int>(i1->x) + 10, static_cast<int>(i1->y) + 15) == Color::rgb(255, 0, 0));
        if (layout::Fragment const* i7 = box_of("i7"))
            CHECK(canvas.pixel(static_cast<int>(i7->x) + 15, static_cast<int>(i7->y) + 10) == Color::rgb(255, 255, 255));
    }

    // --- Scaling: shrinking averages, growing repeats ------------------------------------
    {
        Bitmap source(4, 2, Color::rgb(0, 0, 0));
        source.set_pixel(0, 0, Color::rgb(255, 255, 255));
        source.set_pixel(1, 0, Color::rgb(255, 255, 255));
        source.set_pixel(0, 1, Color::rgb(255, 255, 255));
        source.set_pixel(1, 1, Color::rgb(255, 255, 255));
        Bitmap small(2, 1, Color::rgb(0, 128, 0));
        small.draw_scaled(source, Rect { 0, 0, 2, 1 });
        CHECK(small.pixel(0, 0) == Color::rgb(255, 255, 255));
        CHECK(small.pixel(1, 0) == Color::rgb(0, 0, 0));
        Bitmap mixed(1, 1, Color::rgb(0, 128, 0));
        mixed.draw_scaled(source, Rect { 0, 0, 1, 1 });
        CHECK(mixed.pixel(0, 0) == Color::rgb(127, 127, 127)); // half white, half black
        Bitmap large(8, 4, Color::rgb(0, 128, 0));
        large.draw_scaled(source, Rect { 0, 0, 8, 4 });
        CHECK(large.pixel(3, 3) == Color::rgb(255, 255, 255));
        CHECK(large.pixel(4, 0) == Color::rgb(0, 0, 0));
        // Transparent source pixels leave the ground alone.
        Bitmap clear(2, 2, Color::rgba(0, 0, 0, 0));
        Bitmap ground(2, 2, Color::rgb(9, 9, 9));
        ground.draw_scaled(clear, Rect { 0, 0, 2, 2 });
        CHECK(ground.pixel(1, 1) == Color::rgb(9, 9, 9));
        Bitmap clipped(3, 3, Color::rgb(9, 9, 9));
        clipped.draw_scaled(source, Rect { -2, -1, 4, 2 }); // partly off the canvas
        CHECK(clipped.pixel(0, 0) == Color::rgb(0, 0, 0));
        CHECK(clipped.pixel(2, 2) == Color::rgb(9, 9, 9));
    }

    // --- A block inside inline content takes lines of its own ------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p { margin: 0 }
</style></head><body><p>aa <span>bb<div>cc</div>dd</span> ee</p></body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text)
                    return candidate;
            }
            return nullptr;
        };
        layout::TextRun const* aa = run_of(U"aa");
        layout::TextRun const* bb = run_of(U"bb");
        layout::TextRun const* cc = run_of(U"cc");
        layout::TextRun const* dd = run_of(U"dd");
        layout::TextRun const* ee = run_of(U"ee");
        if (CHECK(aa && bb && cc && dd && ee)) {
            CHECK_EQ(aa->baseline_y, bb->baseline_y);
            CHECK_EQ(cc->baseline_y - aa->baseline_y, 20.0f); // the block starts a line of its own
            CHECK_EQ(dd->baseline_y - cc->baseline_y, 20.0f); // and what follows starts another
            CHECK_EQ(dd->baseline_y, ee->baseline_y);
            CHECK_EQ(cc->x, 0.0f);
        }
    }

    // --- A block-level picture inside inline content is a line of its own -------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page page;
        page.document = html::parse_document(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p { margin: 0 }
  img { display: block; width: 40px; height: 30px }
</style></head><body><p>aa <a href="#"><img src="a.png"></a> bb</p></body></html>)HTML");
        page.styles = css::resolve_styles(*page.document);
        auto const picture = std::make_shared<Bitmap const>(Bitmap(20, 30, Color::rgb(255, 0, 0)));
        layout::ImageMap images;
        std::function<void(dom::Node const&)> const gather = [&](dom::Node const& node) {
            if (node.is_element() && static_cast<dom::Element const&>(node).is_html("img"))
                images.emplace(static_cast<dom::Element const*>(&node), layout::PageImage { picture, 1.0f });
            for (dom::Node const* child : node.children())
                gather(*child);
        };
        gather(*page.document);
        page.result = layout::layout_document(*page.document, page.styles, 400, &images);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        layout::Fragment const* box = nullptr;
        std::function<void(layout::Fragment const&)> const find_image = [&](layout::Fragment const& f) {
            if (f.image)
                box = &f;
            for (layout::Fragment const& child : f.children)
                find_image(child);
        };
        find_image(page.result.root);
        layout::TextRun const* aa = nullptr;
        layout::TextRun const* bb = nullptr;
        for (layout::TextRun const* const run : runs) {
            if (run->text == U"aa")
                aa = run;
            if (run->text == U"bb")
                bb = run;
        }
        if (CHECK(box && box->image) && CHECK(aa && bb)) {
            CHECK_EQ(box->image->width, 40.0f); // the picture is there, at its written size
            CHECK_EQ(box->image->height, 30.0f);
            CHECK_EQ(box->image->x, 0.0f); // on a line of its own, at the left
            CHECK_EQ(box->image->y, 20.0f); // the line after aa's
            CHECK(bb->baseline_y >= 50.0f); // and bb on a line after the picture's
            CHECK(bb->baseline_y < 100.0f);
        }
    }

    // --- Generated content: ::before and ::after boxes ---------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p, div { margin: 0 }
  #inline::before { content: "B " }
  #inline::after { content: " A" }
  #blk::after { content: "Z"; display: block; margin-top: 10px }
  #fix::after { content: ""; display: block; clear: both }
  .fl { float: left; width: 30px; height: 50px }
</style></head><body><p id="inline">aa</p><div id="blk">bb</div><div id="fix"><div class="fl"></div>cc</div><p id="tail">dd</p></body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text)
                    return candidate;
            }
            return nullptr;
        };
        layout::TextRun const* b = run_of(U"B");
        layout::TextRun const* aa = run_of(U"aa");
        layout::TextRun const* a = run_of(U"A");
        layout::TextRun const* bb = run_of(U"bb");
        layout::TextRun const* z = run_of(U"Z");
        layout::TextRun const* cc = run_of(U"cc");
        layout::TextRun const* dd = run_of(U"dd");
        if (CHECK(b && aa && a && bb && z && cc && dd)) {
            CHECK_EQ(b->baseline_y, aa->baseline_y); // inline boxes share the line
            CHECK_EQ(aa->baseline_y, a->baseline_y);
            CHECK_EQ(b->x, 0.0f);
            CHECK(b->x < aa->x && aa->x < a->x);
            CHECK_EQ(z->baseline_y - bb->baseline_y, 30.0f); // a line of its own, after its 10 px margin
            CHECK_EQ(z->x, 0.0f);
            // The clearfix: the empty cleared box stands below the float, so
            // the container reaches around it and what follows starts there.
            CHECK(dd->baseline_y - cc->baseline_y >= 50.0f);
        }
    }

    // --- Positioning: relative shifts, absolute boxes in a containing block ------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p, div { margin: 0 }
  #rel { position: relative; left: 10px; top: 5px }
  #cb { position: relative; width: 300px; height: 100px; padding: 10px; border: 2px solid black }
  #abs { position: absolute; top: 20px; left: 30px; width: 50px; height: 40px }
  #br { position: absolute; right: 0; bottom: 0; width: 60px; height: 20px }
  #auto { position: absolute }
  #fix { position: fixed; top: 100px; left: 200px; width: 20px; height: 20px }
</style></head><body><p id="rel">rr</p><div id="cb"><div id="abs"></div>cc<div id="auto">au</div><div id="br"></div></div><p id="after">dd</p><div id="fix"></div></body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            if (f.element) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id && f.style)
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment const* rel = find_box(page.result.root, "rel");
        layout::Fragment const* cb = find_box(page.result.root, "cb");
        layout::Fragment const* abs = find_box(page.result.root, "abs");
        layout::Fragment const* br = find_box(page.result.root, "br");
        layout::Fragment const* automatic = find_box(page.result.root, "auto");
        layout::Fragment const* after = find_box(page.result.root, "after");
        layout::Fragment const* fix = find_box(page.result.root, "fix");
        if (CHECK(rel && cb && abs && br && automatic && after && fix)) {
            CHECK_EQ(rel->x, 10.0f); // shifted right and down, still taking its room in flow
            CHECK_EQ(rel->y, 5.0f);
            CHECK(rel->positioned);
            CHECK(!rel->runs.empty() && rel->runs[0].x == 10.0f);
            CHECK_EQ(cb->y, 20.0f); // the shifted box left its 20 px in the flow
            CHECK_EQ(cb->width, 324.0f);
            CHECK_EQ(cb->height, 124.0f);
            CHECK_EQ(abs->x, 32.0f); // the padding box's left plus left: 30px
            CHECK_EQ(abs->y, 42.0f);
            CHECK_EQ(abs->width, 50.0f);
            CHECK_EQ(abs->height, 40.0f);
            CHECK(abs->positioned);
            CHECK_EQ(br->x, 262.0f); // anchored at the padding box's right and bottom
            CHECK_EQ(br->y, 122.0f);
            CHECK_EQ(automatic->x, 12.0f); // its static position: below the line of "cc"
            CHECK_EQ(automatic->y, 52.0f);
            CHECK_EQ(automatic->width, 20.0f); // shrink-to-fit around "au"
            CHECK_EQ(after->y, 144.0f); // the absolute boxes took no room
            CHECK_EQ(fix->x, 200.0f); // fixed: against the initial containing block
            CHECK_EQ(fix->y, 100.0f);
        }
    }

    // --- The static position in a block that reads from the right ---------------
    // A box with no offsets stands where it would have been, so its start
    // edge — its right, here — meets the static position. The direction
    // that decides is the one of the block the box was written in, not the
    // one of the block that ends up containing it.
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { margin: 0 }
  #cb { position: relative; direction: rtl; width: 300px; height: 100px; padding: 10px;
        border: 2px solid black }
  #back { position: absolute; width: 50px; height: 20px }
  #ltr { direction: ltr }
  #forward { position: absolute; width: 40px; height: 20px }
  #flex { display: flex; direction: rtl; width: 200px; height: 30px; margin-top: 10px }
  #initem { position: absolute; width: 30px; height: 10px }
</style></head><body><div id="cb"><div id="back"></div><div id="ltr"><div id="forward"></div></div>
<div id="flex"><div id="initem"></div></div></div></body></html>)HTML",
            400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            if (f.element) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id && f.style)
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment const* back = find_box(page.result.root, "back");
        layout::Fragment const* forward = find_box(page.result.root, "forward");
        layout::Fragment const* in_item = find_box(page.result.root, "initem");
        if (CHECK(back && forward && in_item)) {
            // The content box runs from 12 to 312: the right-to-left box
            // reaches back from 312, the left-to-right one starts at 12.
            CHECK_EQ(back->x, 262.0f);
            CHECK_EQ(back->y, 12.0f);
            CHECK_EQ(forward->x, 12.0f);
            CHECK_EQ(forward->y, 12.0f);
            // A flex container records its own, and a 200-wide box in a
            // right-to-left block settles at its right: content ending at
            // 312, so the item reaches back from there.
            CHECK_EQ(in_item->x, 282.0f);
        }
    }

    // --- Translate transforms: moved after layout, the flow untouched ------------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { margin: 0; width: 100px; height: 20px }
  p { margin: 0 }
  #t1 { transform: translate(10px, 5px) }
  #t2 { transform: translateX(-100%) }
  #t3 { transform: translate3d(50%, 25%, 0) rotate(45deg) }
  #t4 { translate: 3px 4px }
  #t5 { transform: none }
</style></head><body><div id="t1"></div><div id="t2"></div><div id="t3"></div><div id="t4"></div><div id="t5"></div><p id="after">x</p></body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            if (f.element) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id && f.style)
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment const* t1 = find_box(page.result.root, "t1");
        layout::Fragment const* t2 = find_box(page.result.root, "t2");
        layout::Fragment const* t3 = find_box(page.result.root, "t3");
        layout::Fragment const* t4 = find_box(page.result.root, "t4");
        layout::Fragment const* t5 = find_box(page.result.root, "t5");
        layout::Fragment const* after = find_box(page.result.root, "after");
        if (CHECK(t1 && t2 && t3 && t4 && t5 && after)) {
            CHECK_EQ(t1->x, 10.0f); // moved by its translation
            CHECK_EQ(t1->y, 5.0f);
            CHECK(t1->stacking_context);
            CHECK_EQ(t2->x, -100.0f); // a full width to the left: off the page
            CHECK_EQ(t2->y, 20.0f);
            // More than a move: the box stays where it was laid, and its
            // transform takes its middle half a width along and a quarter
            // of its height down, turned about it.
            CHECK_EQ(t3->x, 0.0f);
            CHECK_EQ(t3->y, 40.0f);
            if (CHECK(t3->transform != nullptr)) {
                double x = 0;
                double y = 0;
                CHECK(t3->transform->map(50, 10, x, y));
                CHECK(x > 99.999 && x < 100.001 && y > 14.999 && y < 15.001);
            }
            CHECK_EQ(t4->x, 3.0f); // the translate property
            CHECK_EQ(t4->y, 64.0f);
            CHECK_EQ(t5->x, 0.0f);
            CHECK(!t5->stacking_context);
            CHECK_EQ(after->y, 100.0f); // the flow never moved
        }
    }

    // --- Margins collapsing through parents and empty boxes (CSS 2.1 §8.3.1) ------
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 8px; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p { margin: 16px 0 }
  .bordered { border-top: 1px solid black }
  .padded { padding-bottom: 5px }
  .empty { margin: 30px 0 }
  .neg { margin-top: -10px }
</style></head><body>
<div id="wrap"><p id="first">first</p><p id="second">second</p></div>
<div id="bordered" class="bordered"><p id="inbordered">bordered</p></div>
<div id="empty" class="empty"></div>
<p id="after">after</p>
<div id="padded" class="padded"><p id="inpadded">padded</p></div>
<p id="last" class="neg">last</p>
</body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        auto const top_of = [&](std::string_view id) {
            layout::Fragment const* box = find_box(page.result.root, id);
            return box ? box->y : -1.0f;
        };
        auto const height_of = [&](std::string_view id) {
            layout::Fragment const* box = find_box(page.result.root, id);
            return box ? box->height : -1.0f;
        };
        // body's 8 and the first paragraph's 16 meet through the wrapper: 16.
        CHECK_EQ(top_of("wrap"), 16.0f);
        CHECK_EQ(top_of("first"), 16.0f);
        CHECK_EQ(top_of("second"), 52.0f);
        // The last paragraph's bottom margin reaches out of the wrapper.
        CHECK_EQ(height_of("wrap"), 56.0f);
        CHECK_EQ(top_of("bordered"), 88.0f);
        // A top border stops the collapse: the margin stays inside.
        CHECK_EQ(top_of("inbordered"), 105.0f);
        CHECK_EQ(height_of("bordered"), 37.0f);
        // An empty box's margins meet with its neighbours': one margin of 30.
        CHECK_EQ(height_of("empty"), 0.0f);
        CHECK_EQ(top_of("after"), 155.0f);
        CHECK_EQ(top_of("padded"), 191.0f);
        CHECK_EQ(top_of("inpadded"), 191.0f);
        // Bottom padding keeps the last child's margin inside.
        CHECK_EQ(height_of("padded"), 41.0f);
        // A negative margin adds to a positive one.
        CHECK_EQ(top_of("last"), 222.0f);
        // The page ends with the collapsed body/paragraph bottom margin.
        CHECK_EQ(page.result.page_height, 258.0f);
    }

    // --- An empty box a min-height holds open takes its room (CSS 2.1
    // §8.3.1: only a zero min-height collapses through) ----------------------
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0 }
  div { margin: 10px 0 }
  .held { min-height: 50px }
  .calc { min-height: calc(20px + 0%) }
  .percent { min-height: 50% }
</style></head><body>
<div id="a" class="held"></div><div id="b" class="held"></div><div id="c" class="calc"></div>
<div id="d" class="percent"></div><div id="e"></div>
</body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        auto const top_of = [&](std::string_view id) {
            layout::Fragment const* box = find_box(page.result.root, id);
            return box ? box->y : -1.0f;
        };
        CHECK_EQ(top_of("a"), 10.0f);
        CHECK_EQ(top_of("b"), 70.0f);
        CHECK_EQ(top_of("c"), 130.0f);
        // A percentage of an auto height is none: d collapses through, and
        // its margins with e's leave one margin of 10.
        CHECK_EQ(top_of("e"), 160.0f);
    }

    // --- min-width, max-width, min-height, max-height -------------------------------
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { margin: 0 }
  #capped { max-width: 100px }
  #floored { width: 50px; min-width: 200px }
  #pct { max-width: 50% }
  #tall { height: 10px; min-height: 30px }
  #short { height: 100px; max-height: 40px }
  #auto { max-height: 5px }
  #fl { float: left; max-width: 60px }
  #row { display: flex; width: 400px }
  #item { flex: 1; max-width: 120px }
  #none { max-width: none; min-width: auto }
</style></head><body>
<div id="capped">x</div>
<div id="floored">x</div>
<div id="pct">x</div>
<div id="tall">x</div>
<div id="short">x</div>
<div id="auto">x</div>
<div id="fl">a b c d e f g h i j k l</div>
<div id="row"><div id="item">x</div></div>
<div id="none">x</div>
</body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        auto const width_of = [&](std::string_view id) {
            layout::Fragment const* box = find_box(page.result.root, id);
            return box ? box->width : -1.0f;
        };
        auto const height_of = [&](std::string_view id) {
            layout::Fragment const* box = find_box(page.result.root, id);
            return box ? box->height : -1.0f;
        };
        CHECK_EQ(width_of("capped"), 100.0f); // an auto width, held by its maximum
        CHECK_EQ(width_of("floored"), 200.0f); // a written width, raised to its minimum
        CHECK_EQ(width_of("pct"), 200.0f); // a percentage against the container
        CHECK_EQ(height_of("tall"), 30.0f);
        CHECK_EQ(height_of("short"), 40.0f);
        CHECK_EQ(height_of("auto"), 5.0f); // an auto height, held by its maximum
        CHECK_EQ(width_of("fl"), 60.0f); // a float's shrink-to-fit, held by its maximum
        CHECK_EQ(width_of("item"), 120.0f); // a growing flex item, held by its maximum
        CHECK_EQ(width_of("none"), 400.0f);
    }

    // --- A float's percentage height, and an out-of-flow child's margin ---------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p, div { margin: 0 }
  #cb { height: 200px }
  #fl { float: left; width: 40px; height: 50% }
  #frame { float: left; border: 0 }
  #box { position: relative; margin-top: 30px }
  #abs { position: absolute; margin-top: 48px; width: 10px; height: 10px }
</style></head><body><div id="cb"><div id="fl"></div><iframe id="frame" height="50%"></iframe></div><p>pp</p><div id="box"><div id="abs"></div></div></body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment const* fl = find_box(page.result.root, "fl");
        layout::Fragment const* frame = find_box(page.result.root, "frame");
        layout::Fragment const* box = find_box(page.result.root, "box");
        if (CHECK(fl && frame && box)) {
            // A float's percentage height is of its containing block's written
            // height, for a box and for a replaced element alike.
            CHECK_EQ(fl->height, 100.0f);
            CHECK_EQ(frame->height, 100.0f);
            // An absolutely positioned first child's margin stays out of its
            // parent's: the box stands at its own 30 px margin below the line.
            CHECK_EQ(box->y, 250.0f);
        }
    }

    // --- inline-block: an atomic box on the line, laid out as a block inside ------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p { margin: 0 }
  .ib { display: inline-block; width: 50px; padding: 5px; border: 1px solid black; margin: 2px 4px }
  .bare { display: inline-block }
  .clip { overflow: hidden; height: 10px }
  #fl { float: left }
  #abs { position: absolute }
</style></head><body>
<p>aa <span id="one" class="ib">bb</span> cc</p>
<p>dd <span id="two" class="bare">ee<br>ff</span> gg</p>
<p>hh <span id="three" class="ib" style="width: auto">ii jj</span> kk</p>
<p><span id="four" class="ib"></span>ll</p>
<div>mm <span id="five" class="bare"><span>nn</span><div id="abs">oo</div></span></div>
<div id="fl"><span id="six" class="ib">pp</span></div>
<p>qq <span id="seven" class="ib clip">rr<br>ss</span> tt</p>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text)
                    return candidate;
            }
            return nullptr;
        };
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::TextRun const* aa = run_of(U"aa");
        layout::TextRun const* bb = run_of(U"bb");
        layout::TextRun const* cc = run_of(U"cc");
        layout::Fragment const* one = find_box(page.result.root, "one");
        if (CHECK(aa && bb && cc && one)) {
            float const g = aa->width / 2; // one glyph of the fixed-pitch face
            CHECK_EQ(one->x, 3 * g + 4); // after "aa" and a space, past its left margin
            CHECK_EQ(one->y, 2.0f); // its top margin
            CHECK_EQ(one->width, 62.0f); // 50 + padding + border
            CHECK_EQ(one->height, 32.0f); // one 20 px line + padding + border
            CHECK_EQ(bb->x, 3 * g + 10); // inside the border and padding
            CHECK_EQ(bb->baseline_y, aa->baseline_y); // its line's baseline is the line's
            CHECK_EQ(cc->x, 4 * g + 70); // past the margin box and a space
        }
        layout::TextRun const* dd = run_of(U"dd");
        layout::TextRun const* ee = run_of(U"ee");
        layout::TextRun const* ff = run_of(U"ff");
        layout::TextRun const* gg = run_of(U"gg");
        layout::Fragment const* two = find_box(page.result.root, "two");
        if (CHECK(aa && dd && ee && ff && gg && two)) {
            float const g = aa->width / 2;
            CHECK_EQ(two->y, 36.0f); // the first paragraph was 36 px tall: the box's margin box
            CHECK_EQ(two->width, 2 * g); // shrink-to-fit: the wider of its two lines
            CHECK_EQ(two->height, 40.0f);
            CHECK_EQ(ff->baseline_y, dd->baseline_y); // the last line's baseline is the line's
            CHECK_EQ(gg->baseline_y, dd->baseline_y);
            CHECK_EQ(dd->baseline_y - ee->baseline_y, 20.0f);
            CHECK_EQ(dd->baseline_y - aa->baseline_y, 48.0f); // 36 down, and the baseline 12 lower in a 40 px line
        }
        layout::TextRun const* hh = run_of(U"hh");
        layout::TextRun const* ii = run_of(U"ii");
        layout::TextRun const* jj = run_of(U"jj");
        layout::TextRun const* kk = run_of(U"kk");
        layout::Fragment const* three = find_box(page.result.root, "three");
        if (CHECK(aa && hh && ii && jj && kk && three)) {
            float const g = aa->width / 2;
            CHECK_EQ(three->width, 5 * g + 12); // an auto width shrinks to its content
            CHECK_EQ(ii->baseline_y, hh->baseline_y);
            CHECK_EQ(jj->baseline_y, hh->baseline_y);
            CHECK_EQ(kk->x, 9 * g + 20);
        }
        layout::TextRun const* ll = run_of(U"ll");
        layout::Fragment const* four = find_box(page.result.root, "four");
        if (CHECK(ll && four)) {
            CHECK_EQ(four->x, 4.0f);
            CHECK_EQ(four->width, 62.0f);
            CHECK_EQ(four->height, 12.0f); // no lines: the edges alone
            CHECK_EQ(four->y + four->height + 2, ll->baseline_y); // no line box: the bottom margin edge sits on the baseline
        }
        layout::TextRun const* nn = run_of(U"nn");
        layout::TextRun const* oo = run_of(U"oo");
        if (CHECK(nn && oo)) {
            // The absolutely positioned block inside stands at its static
            // position: the line below its sibling's, moved with the box.
            CHECK_EQ(oo->x, nn->x);
            CHECK_EQ(oo->baseline_y - nn->baseline_y, 20.0f);
        }
        layout::Fragment const* fl = find_box(page.result.root, "fl");
        layout::Fragment const* six = find_box(page.result.root, "six");
        if (CHECK(fl && six)) {
            CHECK_EQ(fl->width, 70.0f); // the float shrinks to the inline-block's margin box
            CHECK_EQ(six->x, fl->x + 4);
        }
        layout::TextRun const* qq = run_of(U"qq");
        layout::TextRun const* ss = run_of(U"ss");
        layout::TextRun const* tt = run_of(U"tt");
        layout::Fragment const* seven = find_box(page.result.root, "seven");
        if (CHECK(qq && ss && tt && seven)) {
            CHECK_EQ(qq->x, 70.0f); // beside the float
            CHECK_EQ(seven->height, 22.0f); // the written height, edges around
            // Clipped, with its last line below its bottom margin edge: the
            // higher of the two, the margin edge, sits on the baseline.
            CHECK_EQ(seven->y + seven->height + 2, qq->baseline_y);
            CHECK(ss->baseline_y > qq->baseline_y);
            CHECK_EQ(tt->baseline_y, qq->baseline_y);
        }
    }

    // --- the central baseline of a vertical line (css-writing-modes-4 §4.2) ---
    {
        // Down the page, with text-orientation mixed, a line's boxes align
        // on their central baselines: the runs of two sizes stand with
        // their em boxes' middles on one line, each drawn on its own
        // alphabetic baseline, which in vertical-rl lies half of what its
        // ascent exceeds its descent by to the LEFT of the central one; an
        // inline-block without lines is centered on it.
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 20px; line-height: 1 }
  div { writing-mode: vertical-rl; height: 400px }
  .big { font-size: 40px }
  .ib { display: inline-block; width: 30px; height: 10px }
</style></head><body><div>aa<span class="big">bb</span><span class="ib" id="ib"></span></div></body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        layout::TextRun const* aa = nullptr;
        layout::TextRun const* bb = nullptr;
        for (layout::TextRun const* const run : runs) {
            if (run->text == U"aa")
                aa = run;
            else if (run->text == U"bb")
                bb = run;
        }
        std::function<layout::Fragment const*(layout::Fragment const&)> find_ib
            = [&](layout::Fragment const& fragment) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id"); attribute && attribute->value == "ib")
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_ib(child))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment const* ib = find_ib(page.result.root);
        if (CHECK(aa && bb && ib && aa->fonts && bb->fonts)) {
            auto const central_of = [](layout::TextRun const& run) {
                text::FaceMetrics const metrics = run.fonts->primary().metrics(run.style->font_size);
                return run.baseline_y + (metrics.ascent - metrics.descent) / 2.0f;
            };
            CHECK(std::abs(central_of(*aa) - central_of(*bb)) < 0.01f); // one central baseline
            CHECK(std::abs(aa->baseline_y - bb->baseline_y) > 1.0f); // and so two alphabetic ones
            CHECK(std::abs(ib->x + ib->width / 2.0f - central_of(*aa)) < 0.01f); // the box astride it
        }
    }

    // --- vertical-align: where a box sits on its line (CSS 2.1 §10.8) ---------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p, div { margin: 0 }
  .box { display: inline-block; width: 10px; height: 36px }
  .top { vertical-align: top }
  .bottom { vertical-align: bottom }
  .middle { vertical-align: middle }
  .up { vertical-align: 6px }
  .pct { vertical-align: -50% }
  .own { vertical-align: 10px }
</style></head><body>
<p>ff<span id="t" class="box top"></span><span id="b" class="box bottom"></span><span id="m" class="box middle"></span>gg</p>
<div class="own">hh</div>
<p>zz</p>
<p>ii<span class="up">jj <span>kk</span></span></p>
<p>aa<sup>bb</sup><sub>cc</sub><span class="up">dd</span><span class="pct">ee</span></p>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text)
                    return candidate;
            }
            return nullptr;
        };
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::TextRun const* aa = run_of(U"aa");
        layout::TextRun const* bb = run_of(U"bb");
        layout::TextRun const* cc = run_of(U"cc");
        layout::TextRun const* dd = run_of(U"dd");
        layout::TextRun const* ee = run_of(U"ee");
        if (CHECK(aa && bb && cc && dd && ee)) {
            CHECK(std::abs(aa->baseline_y - bb->baseline_y - 16.0f / 3.0f) < 0.01f); // super: a third of the parent's em up
            CHECK(std::abs(cc->baseline_y - aa->baseline_y - 16.0f / 5.0f) < 0.01f); // sub: a fifth down
            CHECK_EQ(aa->baseline_y - dd->baseline_y, 6.0f); // a length raises by itself
            CHECK_EQ(ee->baseline_y - aa->baseline_y, 10.0f); // a percentage of the box's own line height, 20 px
            CHECK(bb->style->font_size < aa->style->font_size); // sup and sub are smaller
        }
        layout::TextRun const* ff = run_of(U"ff");
        layout::TextRun const* gg = run_of(U"gg");
        layout::Fragment const* t = find_box(page.result.root, "t");
        layout::Fragment const* b = find_box(page.result.root, "b");
        layout::Fragment const* m = find_box(page.result.root, "m");
        if (CHECK(ff && gg && t && b && m)) {
            // The first paragraph's line holds three 36 px boxes: the
            // middle one's midpoint stands half the face's x-height (7.5 px
            // at 16 px) above the baseline, so it reaches 18 + 3.75 above it
            // and 18 − 3.75 below, more than the text's own ascent and
            // descent: the line is 21.75 + 14.25 = 36 tall and the top and
            // bottom boxes fit within it.
            CHECK_EQ(t->y, 0.0f); // top-aligned: at the line's top
            CHECK_EQ(b->y + b->height, 36.0f); // bottom-aligned: at the line's bottom
            CHECK_EQ(ff->baseline_y, 21.75f); // the baseline 21.75 below the line's top
            CHECK_EQ(gg->baseline_y, ff->baseline_y);
            CHECK_EQ(m->y + m->height / 2, ff->baseline_y - 3.75f); // its midpoint half the x-height above the baseline
            CHECK_EQ(m->y, 0.0f); // so a 36 px box tops out at the line's top
        }
        layout::TextRun const* hh = run_of(U"hh");
        layout::TextRun const* zz = run_of(U"zz");
        layout::TextRun const* ii = run_of(U"ii");
        layout::TextRun const* jj = run_of(U"jj");
        layout::TextRun const* kk = run_of(U"kk");
        if (CHECK(hh && zz && ii && jj && kk)) {
            // A block's own vertical-align does not move its text: the
            // division's line is a plain 20 px line like the paragraph's
            // after it.
            CHECK_EQ(zz->baseline_y - hh->baseline_y, 20.0f);
            // A run nested in a raised span rides with it.
            CHECK_EQ(ii->baseline_y - jj->baseline_y, 6.0f);
            CHECK_EQ(ii->baseline_y - kk->baseline_y, 6.0f);
        }
    }

    // --- A block inside an inline box splits it: the block is a block child ----
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p { margin: 16px 0 }
  #card { border: 2px solid black; padding: 5px; margin: 4px 0; background: #eee }
</style></head><body>
<div id="host">aa <a href="#"><span>bb</span><div id="card">cc<p>dd</p></div>ee</a> ff</div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text)
                    return candidate;
            }
            return nullptr;
        };
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::TextRun const* aa = run_of(U"aa");
        layout::TextRun const* bb = run_of(U"bb");
        layout::TextRun const* cc = run_of(U"cc");
        layout::TextRun const* dd = run_of(U"dd");
        layout::TextRun const* ee = run_of(U"ee");
        layout::TextRun const* ff = run_of(U"ff");
        layout::Fragment const* card = find_box(page.result.root, "card");
        layout::Fragment const* host = find_box(page.result.root, "host");
        if (CHECK(aa && bb && cc && dd && ee && ff && card && host)) {
            float const g = aa->width / 2;
            CHECK_EQ(bb->baseline_y, aa->baseline_y); // the inline content before the block stays on its line
            CHECK_EQ(bb->x, 3 * g);
            CHECK_EQ(card->x, 0.0f); // the block is a child of the containing block: full width, its own edges
            CHECK_EQ(card->width, 400.0f);
            CHECK_EQ(card->y, 24.0f); // below the 20 px line, past its 4 px margin
            CHECK_EQ(cc->x, 7.0f); // inside border and padding
            CHECK_EQ(cc->baseline_y - aa->baseline_y, 31.0f); // 24 down plus border and padding
            CHECK_EQ(dd->baseline_y - cc->baseline_y, 36.0f); // the paragraph's margin inside the card holds
            CHECK_EQ(card->height, 86.0f); // 7 + 20 + 16 + 20 + 16 + 7
            CHECK_EQ(ee->baseline_y - aa->baseline_y, 114.0f); // the content after the block on a new line
            CHECK_EQ(ee->x, 0.0f);
            CHECK_EQ(ff->baseline_y, ee->baseline_y);
            CHECK_EQ(host->height, 134.0f); // 20 + 4 + 86 + 4 + 20
        }
    }

    // --- Lines and formatting-context boxes keep clear of floats along their height
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  .f1 { float: left; width: 50px; height: 75px }
  .f2 { float: left; clear: left; width: 100px; height: 75px }
  .ib { display: inline-block; vertical-align: top; width: 200px; height: 50px }
  .tall { overflow: hidden; height: 100px }
  .wide { overflow: hidden; height: 100px; width: 350px }
</style></head><body>
<div id="a" style="width: 400px; overflow: hidden"><div class="f1"></div><div class="f2"></div><span id="s1" class="ib"></span><span id="s2" class="ib"></span></div>
<div id="b" style="width: 400px; overflow: hidden"><div class="f1"></div><div class="f2"></div><div id="box" class="tall"></div></div>
<div id="c" style="width: 400px; overflow: hidden"><div class="f1"></div><div class="f2"></div><div id="wide" class="wide"></div></div>
</body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment const* s1 = find_box(page.result.root, "s1");
        layout::Fragment const* s2 = find_box(page.result.root, "s2");
        layout::Fragment const* a = find_box(page.result.root, "a");
        if (CHECK(s1 && s2 && a)) {
            CHECK_EQ(s1->x, 50.0f); // beside the first float
            CHECK_EQ(s1->y, 0.0f);
            // The second line spans 50 to 100: the second float (75 to 150)
            // narrows it, and the box fits beside it.
            CHECK_EQ(s2->x, 100.0f);
            CHECK_EQ(s2->y, 50.0f);
            CHECK_EQ(a->height, 150.0f); // the container reaches around its floats
        }
        layout::Fragment const* box = find_box(page.result.root, "box");
        layout::Fragment const* b = find_box(page.result.root, "b");
        if (CHECK(box && b)) {
            // A box of its own context, 100 tall from the top, meets both
            // floats along its height: laid out again in the narrower room.
            CHECK_EQ(box->y, b->y);
            CHECK_EQ(box->x, 100.0f);
            CHECK_EQ(box->width, 300.0f);
        }
        layout::Fragment const* wide = find_box(page.result.root, "wide");
        layout::Fragment const* c = find_box(page.result.root, "c");
        if (CHECK(wide && c)) {
            // A written width that fits beside the first float alone but not
            // both goes below them.
            CHECK_EQ(wide->x, c->x);
            CHECK_EQ(wide->y, c->y + 150.0f);
        }
    }

    // --- Percentage heights resolve against a definite containing height ---------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { margin: 0 }
</style></head><body>
<div id="outer" style="height: 200px"><div id="half" style="height: 50%"></div><div id="auto"><div id="deep" style="height: 25%">x</div></div><div id="capped" style="height: 80%; max-height: 10%"></div></div>
<div id="unknown"><div id="none" style="height: 50%">y</div></div>
<div id="flexc" style="display: flex; height: 100px"><div id="fi" style="height: 50%; width: 20px"></div></div>
<div id="rep" style="height: 100px"><iframe id="fr" height="50%"></iframe></div>
<div id="cb" style="position: relative; height: 120px"><img id="ai" style="position: absolute; height: 50%; width: 10px" src="x.png"></div>
</body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        auto const height_of = [&](std::string_view id) {
            layout::Fragment const* box = find_box(page.result.root, id);
            return box ? box->height : -1.0f;
        };
        CHECK_EQ(height_of("half"), 100.0f); // half of a written 200
        CHECK_EQ(height_of("deep"), 20.0f); // its parent's height is auto: the percentage is auto too
        CHECK_EQ(height_of("capped"), 20.0f); // max-height in percent holds it
        CHECK_EQ(height_of("none"), 20.0f); // no definite base anywhere: auto
        CHECK_EQ(height_of("fi"), 50.0f); // a flex item's percentage against the container's definite height
        CHECK_EQ(height_of("fr"), 54.0f); // a replaced box's height attribute in percent, inside an iframe's 2px border
        CHECK_EQ(height_of("ai"), 60.0f); // an absolutely positioned picture against its containing block
    }

    // --- Table cells stand side by side as top-aligned inline-blocks, until tables land
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  td, th { padding: 0 }
</style></head><body>
<table><tr><th id="h">aa</th><td id="c">bb<div>cc</div></td><td id="d">dd</td></tr></table>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text)
                    return candidate;
            }
            return nullptr;
        };
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::TextRun const* aa = run_of(U"aa");
        layout::TextRun const* bb = run_of(U"bb");
        layout::TextRun const* cc = run_of(U"cc");
        layout::TextRun const* dd = run_of(U"dd");
        layout::Fragment const* h = find_box(page.result.root, "h");
        layout::Fragment const* c = find_box(page.result.root, "c");
        layout::Fragment const* d = find_box(page.result.root, "d");
        if (CHECK(aa && bb && cc && dd && h && c && d)) {
            // A table: 2px of border-spacing around each cell, the columns
            // as wide as their content, every cell as tall as its row.
            float const g = aa->width / 2;
            CHECK_EQ(h->x, 2.0f);
            CHECK_EQ(h->width, 2 * g); // each column shrinks to its content
            CHECK_EQ(c->x, 2 * g + 4); // the next cell past the gutter
            CHECK_EQ(c->height, 40.0f); // its block inside stays inside: two lines
            CHECK_EQ(h->height, 40.0f); // the row's height is every cell's
            CHECK_EQ(cc->x, c->x); // the block is the cell's, full width of the cell
            CHECK_EQ(d->x, 4 * g + 6);
            CHECK_EQ(h->y, c->y); // the cells start at the row's top
            CHECK_EQ(d->y, c->y);
            CHECK_EQ(aa->baseline_y, dd->baseline_y); // both centered in the row
            CHECK(aa->style->bold()); // th is bold
        }
    }

    // --- Replaced boxes on a line carry their edges; the embedded kinds are 300 by 150
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  p { margin: 0 }
  #pic { width: 20px; height: 10px; margin: 1px 4px; border: 2px solid black; padding: 3px }
  #box { width: 30px; margin-left: 5px }
</style></head><body>
<p>aa<img id="pic" src="x.png">bb</p>
<p><iframe id="frame"></iframe></p>
<p><canvas id="canvas" width="100" height="50"></canvas></p>
<p>cc<input id="box" type="checkbox">dd</p>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text)
                    return candidate;
            }
            return nullptr;
        };
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& fragment, std::string_view id) -> layout::Fragment const* {
            if (fragment.element) {
                if (dom::Attr const* attribute = fragment.element->find_attribute("id");
                    attribute && attribute->value == id)
                    return &fragment;
            }
            for (layout::Fragment const& child : fragment.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::TextRun const* aa = run_of(U"aa");
        layout::TextRun const* bb = run_of(U"bb");
        layout::Fragment const* pic = find_box(page.result.root, "pic");
        if (CHECK(aa && bb && pic && pic->image)) {
            float const g = aa->width / 2;
            CHECK_EQ(pic->x, 2 * g + 4); // past its left margin
            CHECK_EQ(pic->width, 30.0f); // border box: 20 + padding and border each side
            CHECK_EQ(pic->height, 20.0f);
            CHECK_EQ(pic->image->x, pic->x + 5); // the picture inside border and padding
            CHECK_EQ(pic->image->width, 20.0f);
            CHECK_EQ(pic->y + pic->height + 1, aa->baseline_y); // the bottom margin edge on the baseline
            CHECK_EQ(bb->x, 2 * g + 38); // margin, border box, margin
        }
        layout::Fragment const* frame = find_box(page.result.root, "frame");
        layout::Fragment const* canvas = find_box(page.result.root, "canvas");
        if (CHECK(frame && canvas)) {
            // No picture, no size written: 300 by 150 (CSS 2.1 §10.3.2), inside
            // the 2px border an iframe has.
            CHECK_EQ(frame->width, 304.0f);
            CHECK_EQ(frame->height, 154.0f);
            if (CHECK(frame->image)) {
                CHECK_EQ(frame->image->width, 300.0f);
                CHECK_EQ(frame->image->height, 150.0f);
            }
            CHECK_EQ(canvas->width, 100.0f); // its attributes size it
            CHECK_EQ(canvas->height, 50.0f);
        }
        layout::TextRun const* cc = run_of(U"cc");
        layout::TextRun const* dd = run_of(U"dd");
        layout::Fragment const* box = find_box(page.result.root, "box");
        if (CHECK(cc && dd && box && box->control)) {
            float const g = cc->width / 2;
            CHECK_EQ(box->x, 2 * g + 5); // a control's margin goes around its own box
            CHECK_EQ(box->width, 30.0f);
            CHECK_EQ(dd->x, 2 * g + 35 + 3); // the UA sheet's 3 px right margin on a checkbox
        }
    }

    // box-sizing: border-box — a written width, its bounds and a flex basis
    // name the border box, so the padding and the borders come off them; the
    // content floors at zero when they are wider than the written size. The
    // content-box box beside the first one is the control.
    {
        constexpr std::string_view html = R"(<!doctype html>
<html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { box-sizing: border-box }
  #w, #cb { width: 200px; padding: 0 10px; border-left: 5px solid; border-right: 5px solid }
  #cb { box-sizing: content-box }
  #mx { max-width: 200px; padding: 0 20px }
  #mn { width: 50px; min-width: 200px; padding: 0 20px }
  #pc { width: 50%; padding: 0 10px }
  #sm { width: 10px; padding: 0 20px }
  #h { height: 100px; padding: 20px 0; border-top: 5px solid; border-bottom: 5px solid }
  #flex { display: flex }
  #flex > div { flex: 0 0 100px; padding: 0 10px; border-left: 5px solid; border-right: 5px solid }
</style></head><body>
<div id=w><div id=wi>x</div></div>
<div id=cb><div id=cbi>x</div></div>
<div id=mx><div id=mxi>x</div></div>
<div id=mn><div id=mni>x</div></div>
<div id=pc><div id=pci>x</div></div>
<div id=sm><div id=smi>x</div></div>
<div id=h></div>
<div id=flex><div id=f1>a</div><div id=f2>b</div></div>
</body></html>)";
        Page const page = lay_out(html, 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            if (f.element) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id)
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find(child, id))
                    return found;
            }
            return nullptr;
        };
        auto const box_of = [&](std::string_view id) { return find(page.result.root, id); };

        // A written width is the border box: 200 across, 170 of content.
        if (layout::Fragment const* w = box_of("w"); CHECK(w != nullptr)) {
            CHECK_EQ(w->width, 200.0f);
            if (layout::Fragment const* inner = box_of("wi"); CHECK(inner != nullptr))
                CHECK_EQ(inner->width, 170.0f); // 200 - 20 padding - 10 border
        }
        // The control: content-box puts the edges outside the 200.
        if (layout::Fragment const* cb = box_of("cb"); CHECK(cb != nullptr)) {
            CHECK_EQ(cb->width, 230.0f);
            if (layout::Fragment const* inner = box_of("cbi"); CHECK(inner != nullptr))
                CHECK_EQ(inner->width, 200.0f);
        }
        // A maximum names the border box: the auto width stops at 200.
        if (layout::Fragment const* mx = box_of("mx"); CHECK(mx != nullptr)) {
            CHECK_EQ(mx->width, 200.0f);
            if (layout::Fragment const* inner = box_of("mxi"); CHECK(inner != nullptr))
                CHECK_EQ(inner->width, 160.0f);
        }
        // So does a minimum: it lifts the border box from 50 to 200.
        if (layout::Fragment const* mn = box_of("mn"); CHECK(mn != nullptr)) {
            CHECK_EQ(mn->width, 200.0f);
            if (layout::Fragment const* inner = box_of("mni"); CHECK(inner != nullptr))
                CHECK_EQ(inner->width, 160.0f);
        }
        // A percentage resolves first, then the edges come off it.
        if (layout::Fragment const* pc = box_of("pc"); CHECK(pc != nullptr)) {
            CHECK_EQ(pc->width, 200.0f); // 50% of 400
            if (layout::Fragment const* inner = box_of("pci"); CHECK(inner != nullptr))
                CHECK_EQ(inner->width, 180.0f);
        }
        // Edges wider than the written width: the content floors at zero and
        // the border box is the edges themselves.
        if (layout::Fragment const* sm = box_of("sm"); CHECK(sm != nullptr)) {
            CHECK_EQ(sm->width, 40.0f);
            if (layout::Fragment const* inner = box_of("smi"); CHECK(inner != nullptr))
                CHECK_EQ(inner->width, 0.0f);
        }
        // A written height is the border box too.
        if (layout::Fragment const* h = box_of("h"); CHECK(h != nullptr))
            CHECK_EQ(h->height, 100.0f); // 50 of content, 40 padding, 10 border
        // A flex basis names the border box: each item is 100 across, the
        // second starting where the first ends.
        if (layout::Fragment const* f1 = box_of("f1"); CHECK(f1 != nullptr))
            CHECK_EQ(f1->width, 100.0f);
        if (layout::Fragment const* f2 = box_of("f2"); CHECK(f2 != nullptr)) {
            CHECK_EQ(f2->width, 100.0f);
            CHECK_EQ(f2->x, 100.0f);
        }
    }

    // --- List markers: outside in the padding, inside on the line --------------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  ol, ul { margin: 0; padding: 0 }
  #out { list-style-position: outside }
  #in { list-style-position: inside }
  #empty { list-style: square inside }
</style></head><body>
  <ol id="out"><li>a</li></ol>
  <ol id="in"><li>b</li></ol>
  <ul id="empty"><li></li></ul>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        std::vector<layout::Fragment const*> boxes;
        auto const collect_boxes = [&](auto&& self, layout::Fragment const& f) -> void {
            if (f.element)
                boxes.push_back(&f);
            for (layout::Fragment const& child : f.children)
                self(self, child);
        };
        collect_boxes(collect_boxes, page.result.root);
        auto const box_of = [&](std::string_view id) -> layout::Fragment const* {
            for (layout::Fragment const* box : boxes) {
                dom::Attr const* attribute = box->element ? box->element->find_attribute("id") : nullptr;
                if (attribute && attribute->value == id)
                    return box;
            }
            return nullptr;
        };
        auto const run_of = [&](std::u32string_view text, bool negative) -> layout::TextRun const* {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text && (candidate->x < 0) == negative)
                    return candidate;
            }
            return nullptr;
        };
        // An outside marker hangs to the left of the content box, which is
        // why a list with its padding zeroed loses it off the page edge.
        layout::TextRun const* out_marker = run_of(U"1.", true);
        layout::TextRun const* a = run_of(U"a", false);
        if (CHECK(out_marker && a)) {
            CHECK(out_marker->x < 0);
            CHECK_EQ(a->x, 0.0f); // the content starts at the box, marker or no marker
        }
        // An inside marker is the first thing on the item's own first line,
        // so it starts at the content edge and the text follows it.
        layout::TextRun const* in_marker = run_of(U"1.", false);
        layout::TextRun const* b = run_of(U"b", false);
        if (CHECK(in_marker && b)) {
            CHECK_EQ(in_marker->x, 0.0f);
            CHECK(b->x > in_marker->x); // a space stands between the marker and the text
            CHECK_EQ(in_marker->baseline_y, b->baseline_y); // one line, not two
        }
        // An item holding nothing but an inside marker is not an empty box:
        // it makes a line, and its list is as tall as that line.
        layout::TextRun const* square = run_of(U"▪", false);
        layout::Fragment const* empty_list = box_of("empty");
        if (CHECK(square && empty_list)) {
            CHECK_EQ(square->x, 0.0f);
            CHECK_EQ(empty_list->height, 20.0f);
        }
    }

    // --- A marker's number is the list-item counter's ---------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  ol { margin: 0 }
</style></head><body>
  <ol start="5"><li>a</li><li>b</li><li value="20">c</li><li>d</li></ol>
  <ol type="a"><li>e</li></ol>
  <ol><li>f</li></ol>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const has = [&](std::u32string_view text) {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text)
                    return true;
            }
            return false;
        };
        CHECK(has(U"5.") && has(U"6.")); // start puts the counter one below the first number
        CHECK(has(U"20.") && has(U"21.")); // value writes it, and the next item carries on
        CHECK(has(U"a.")); // type names the counter style
        CHECK(has(U"1.")); // a list of its own resets the counter it shares
        CHECK(!has(U"7.")); // the item after value=20 is not 7
    }

    // --- A closed details shows its summary; the rest is laid out, not shown ---
    {
        text::FontManager::instance().set_system_fonts(false);
        // HTML §15.3.11: the details-content slot of a closed details is
        // content-visibility: hidden, so what it holds has boxes scripts can
        // measure (below the summary, at the details' width) but none that
        // paint, and the details is only as tall as its summary. Open and
        // laid out as a flex column, the summary keeps its marker.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  #inner { width: 100px; height: 100px }
  #flex { display: flex; flex-direction: column }
</style></head><body>
  <details id="closed"><summary>sum</summary><div id="inner"></div>hidden words</details>
  <details id="flex" open><summary>open</summary>shown</details>
</body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view, bool)> find_box
            = [&](layout::Fragment const& f, std::string_view id, bool skipped) -> layout::Fragment const* {
            if (f.element) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id && f.style)
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find_box(child, id, skipped))
                    return found;
            }
            if (skipped) {
                for (layout::Fragment const& child : f.skipped) {
                    if (layout::Fragment const* found = find_box(child, id, skipped))
                        return found;
                }
            }
            return nullptr;
        };
        layout::Fragment const* closed = find_box(page.result.root, "closed", false);
        CHECK(closed != nullptr);
        CHECK(find_box(page.result.root, "inner", false) == nullptr); // nothing painted
        layout::Fragment const* inner = find_box(page.result.root, "inner", true);
        CHECK(inner != nullptr);
        if (closed && inner) {
            CHECK_EQ(closed->height, 20.0f); // the summary's line alone
            CHECK_EQ(inner->y, closed->y + 20.0f); // measured below the summary
            CHECK_EQ(inner->width, 100.0f);
            CHECK_EQ(inner->height, 100.0f);
        }
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const has = [&](std::u32string_view text) {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text.find(text) != std::u32string::npos)
                    return true;
            }
            return false;
        };
        CHECK(!has(U"hidden")); // the closed details' text paints nowhere
        CHECK(has(U"▸")); // the closed summary's marker
        CHECK(has(U"▾")); // the open flex item's marker
        CHECK(has(U"shown"));
    }

    // --- A justified line fills the width it was given -------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // Fixed pitch at 16px: a glyph is 10 wide, so a two-letter word is
        // 20 and a space is 10. Eight words with their seven spaces come to
        // 230 of the 250 the box gives and the ninth will not fit — so the
        // first line has 20 to share out and the second holds the last two.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { width: 250px }
</style></head><body>
  <div style="text-align: justify">aa bb cc dd ee ff gg hh ii jj</div>
  <div style="text-align: justify; text-align-last: justify">ka kb kc kd ke kf kg kh ki kj</div>
  <div style="text-align: justify; text-justify: none">na nb nc nd ne nf ng nh ni nj</div>
  <div style="text-align: left; text-align-last: right">ra rb</div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const candidate : runs) {
                if (candidate->text == text)
                    return candidate;
            }
            return nullptr;
        };
        auto const ends_at = [](layout::TextRun const* run, float edge) {
            return run->x + run->width > edge - 0.01f && run->x + run->width < edge + 0.01f;
        };
        // The line that was broken reaches both edges: its spaces grew, its
        // words kept the widths their font gave them.
        layout::TextRun const* const aa = run_of(U"aa");
        layout::TextRun const* const hh = run_of(U"hh");
        if (CHECK(aa && hh)) {
            CHECK_EQ(aa->x, 0.0f);
            CHECK_EQ(aa->width, 20.0f);
            CHECK_EQ(hh->width, 20.0f);
            CHECK(ends_at(hh, 250.0f));
        }
        // The last line of the block keeps its start alignment.
        layout::TextRun const* const ii = run_of(U"ii");
        layout::TextRun const* const jj = run_of(U"jj");
        if (CHECK(ii && jj)) {
            CHECK_EQ(ii->x, 0.0f);
            CHECK_EQ(jj->x, 30.0f);
        }
        // Unless text-align-last asks for that one to be stretched too.
        layout::TextRun const* const ki = run_of(U"ki");
        layout::TextRun const* const kj = run_of(U"kj");
        if (CHECK(ki && kj)) {
            CHECK_EQ(ki->x, 0.0f);
            CHECK(ends_at(kj, 250.0f));
        }
        // text-justify: none turns justification off: a space stays a space.
        layout::TextRun const* const nh = run_of(U"nh");
        if (CHECK(nh))
            CHECK_EQ(nh->x, 210.0f);
        // A block's only line is its last one, so text-align-last places it.
        layout::TextRun const* const rb = run_of(U"rb");
        if (CHECK(rb))
            CHECK_EQ(rb->x, 230.0f);
    }

    // --- A block's content can start at the right ------------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // 300 wide with a 1px border, so the content box runs from 1 to 301
        // and a 50-wide word aligned to the right end starts at 251.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { width: 300px; border: 1px solid }
</style></head><body>
  <div style="direction: rtl">aaaaa</div>
  <div dir="RTL">bbbbb</div>
  <div style="direction: rtl; text-align: end">ccccc</div>
  <div style="direction: rtl; text-align: left">ddddd</div>
  <div dir="rtl"><div style="direction: ltr; text-align: match-parent">eeeee</div></div>
  <div dir="ltr"><div style="direction: rtl; text-align: match-parent">fffff</div></div>
  <div>ggggg</div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const x_of = [&](std::u32string_view text, float expected) {
            for (layout::TextRun const* const run : runs) {
                if (run->text == text) {
                    CHECK_EQ(run->x, expected);
                    return;
                }
            }
            CHECK(false);
        };
        x_of(U"aaaaa", 251.0f); // direction alone moves the start edge
        x_of(U"bbbbb", 251.0f); // and the dir attribute does it whatever its case
        x_of(U"ccccc", 1.0f); // end is the left in a right-to-left block
        x_of(U"ddddd", 1.0f); // left stays left either way
        // match-parent takes the parent's alignment resolved against the
        // PARENT's direction, so an ltr child of an rtl block ends up right.
        // The nested div is 302 across inside a 300-wide right-to-left
        // parent, so §10.3.3 hangs the 2 it cannot fit off the LEFT and its
        // content box runs from 0 to 300, not 2 to 302.
        x_of(U"eeeee", 250.0f);
        x_of(U"fffff", 2.0f);
        x_of(U"ggggg", 1.0f); // left-to-right is still where it was
    }

    // --- The room a width leaves over goes to the margins ----------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // §10.3.3. The body is 300 wide with no margin, so every box below
        // has 300 to sit in and 100 of its own.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; width: 300px; font-family: "Sashfold Mono"; font-size: 16px }
  div[id] { width: 100px; height: 10px }
</style></head><body>
  <div id="a"></div>
  <div id="b" style="margin-left: auto"></div>
  <div id="c" style="margin-right: auto"></div>
  <div id="d" style="margin-left: auto; margin-right: auto"></div>
  <div id="e" style="margin-left: 20px"></div>
  <div dir="rtl">
    <div id="f"></div>
    <div id="g" style="margin-right: 20px"></div>
    <div id="h" style="margin-right: auto"></div>
    <div id="i" style="margin-left: auto; margin-right: auto"></div>
    <div id="j" style="width: 400px"></div>
    <div id="k" dir="ltr"></div>
  </div>
</body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> const box_of
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            dom::Attr const* const attribute = f.element ? f.element->find_attribute("id") : nullptr;
            if (attribute && attribute->value == id)
                return &f;
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* const found = box_of(child, id))
                    return found;
            }
            return nullptr;
        };
        auto const x_of = [&](std::string_view id, float expected) {
            layout::Fragment const* const box = box_of(page.result.root, id);
            if (CHECK(box != nullptr))
                CHECK_EQ(box->x, expected);
        };
        x_of("a", 0.0f); // neither margin auto, left to right: it stays put
        x_of("b", 200.0f); // one auto margin takes all the room left over
        x_of("c", 0.0f);
        x_of("d", 100.0f); // both share it, which centres the box
        x_of("e", 20.0f); // a written margin is a written margin
        // In a right-to-left containing block the ignored margin is the
        // LEFT one, so a box that does not fill its room settles right.
        x_of("f", 200.0f);
        x_of("g", 180.0f); // ... after the margin that was written
        x_of("h", 0.0f); // an auto margin is obeyed before the rule applies
        x_of("i", 100.0f);
        x_of("j", -100.0f); // and a box too wide to fit overflows the left
        // It is the CONTAINING block's direction that decides this, not the
        // box's own: an ltr box in an rtl block still settles right.
        x_of("k", 200.0f);
    }

    // --- The indent comes off the end the line starts at -----------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // 300 wide with a 1px border: the content box runs from 1 to 301,
        // and a 50-wide word is 5 glyphs of the mono face at 16px.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { width: 300px; border: 1px solid; text-indent: 30px }
</style></head><body>
  <div>aaaaa</div>
  <div style="direction: rtl">bbbbb</div>
  <div style="direction: rtl; text-align: left">ccccc</div>
  <div style="unicode-bidi: plaintext">ddddd</div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const x_of = [&](std::u32string_view text, float expected) {
            for (layout::TextRun const* const run : runs) {
                if (run->text == text) {
                    CHECK_EQ(run->x, expected);
                    return;
                }
            }
            CHECK(false);
        };
        x_of(U"aaaaa", 31.0f); // left to right: the line starts 30 further in
        // Right to left the line starts at its right end, so the indent
        // comes off there and the word ends 30 short of 301.
        x_of(U"bbbbb", 221.0f);
        // The indent narrows the line whichever end the text is then put
        // at, so a left-aligned line in a right-to-left block does not move.
        x_of(U"ccccc", 1.0f);
        // Under plaintext the paragraph's own direction settles it, and
        // Latin reads left to right.
        x_of(U"ddddd", 31.0f);
    }

    // --- Text that says which way it reads -------------------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // dir=auto takes the direction of the first strongly directional
        // character in the element's own text. The Hebrew is written as
        // character references: spelled out, the source would reorder itself
        // in an editor and stop saying what it looks like it says.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { width: 300px; border: 1px solid }
</style></head><body>
  <div dir="rtl"><div dir="auto">aaaaa</div></div>
  <div dir="ltr"><div dir="auto">&#x5D0;&#x5D1; bbbbb</div></div>
  <div dir="rtl"><div dir="auto">12.34 ccccc</div></div>
  <div dir="ltr"><div dir="auto"><span dir="rtl">&#x5D0;</span>ddddd</div></div>
  <div style="direction: rtl; unicode-bidi: plaintext; white-space: pre">eeeee
&#x5D0;&#x5D1; fffff</div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const x_of = [&](std::u32string_view text, float expected) {
            for (layout::TextRun const* const run : runs) {
                if (run->text == text) {
                    CHECK_EQ(run->x, expected);
                    return;
                }
            }
            CHECK(false);
        };
        // Each inner div is 302 across in a 300-wide parent; where that
        // parent reads right to left the 2 it cannot fit hangs off the left
        // (§10.3.3), which is why these start two earlier than the ltr ones.
        x_of(U"aaaaa", 0.0f); // Latin first: left, though its parent is rtl
        // Hebrew first, so this paragraph reads right to left: the Hebrew
        // sits at the right end and the Latin that follows it in the source
        // is drawn to its left.
        x_of(U"bbbbb", 222.0f);
        x_of(U"ccccc", 60.0f); // digits and a stop are not strong; it steps over them
        // A descendant that states a direction of its own answers for itself,
        // not for the element, so the first strong character here is the d.
        x_of(U"ddddd", 12.0f);
        // unicode-bidi: plaintext gives each paragraph its own direction: the
        // Latin line starts at the left and the Hebrew one at the right, in
        // the same right-to-left block. `white-space: pre` keeps the space
        // inside the word, so the second line arrives as one item \u2014 and it
        // is cut where its level changes, into the Hebrew with the space
        // after it and the Latin, which the reordering then puts the other
        // way round. The Hebrew run is drawn with its characters reversed.
        x_of(U"eeeee", 1.0f);
        x_of(U"fffff", 221.0f);
        x_of(U" \u05D1\u05D0", 271.0f);
    }

    // --- Bidi controls written in the text ---------------------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // The formatting characters of UAX #9 spelled in the markup have the
        // same say as the ones `unicode-bidi` writes: an override holds its
        // text to one direction, a mark is a strong character of no width.
        // They are invisible, so no run carries one.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { width: 300px; border: 1px solid }
</style></head><body>
  <div dir="ltr">&#x202D;&#x5D3;&#x5D2;&#x5D1;&#x5D0;&#x202C;</div>
  <div dir="ltr">&#x202E;abc&#x202C; xyz</div>
  <div dir="ltr">&#x5D0;&#x200E;&#x5D1;</div>
  <div dir="ltr">&#x5D3;&#x5D2;&#x5D1;&#x5D0;</div>
  <div dir="ltr" style="width: 100px">aaaaaaaa&#x202A;bbbbbbbb&#x202C;cccccccc</div>
  <div style="unicode-bidi: bidi-override">&#x5D4;&#x5D5; yy</div>
  <div style="direction: rtl; unicode-bidi: bidi-override">gh ij</div>
  <div dir="ltr">&gt; <span style="unicode-bidi: isolate-override">kl &#x5D6;&#x5D7;</span> mn</div>
  <div dir="ltr"><span style="unicode-bidi: plaintext">&#x5D8;&#x5D9; op</span> qr</div>
  <div dir="ltr">&gt; <bdo dir="rtl">st uv</bdo> wx</div>
  <div dir="ltr"><span dir="rtl">&#x5DA;</span> 12 yz</div>
  <div dir="ltr"><bdi>&#x5DB; ab</bdi> cd</div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const run : runs) {
                if (run->text == text)
                    return run;
            }
            return nullptr;
        };
        auto const x_of = [&](std::u32string_view text, float expected) {
            layout::TextRun const* const run = run_of(text);
            CHECK(run != nullptr);
            if (run)
                CHECK_EQ(run->x, expected);
        };
        // Under a left-to-right override the Hebrew keeps its written order
        // (the fourth div, without one, is drawn reversed as right-to-left
        // text is); under a right-to-left one the Latin is reversed and the
        // text after the pop reads on as before.
        x_of(U"\x05D3\x05D2\x05D1\x05D0", 1.0f);
        x_of(U"cba", 1.0f);
        x_of(U"xyz", 41.0f);
        // A left-to-right mark between two Hebrew letters keeps them in two
        // runs, each in its place: without it they would be one run drawn
        // reversed, with the bet first.
        x_of(U"\x05D0", 1.0f);
        x_of(U"\x05D1", 11.0f);
        x_of(U"\x05D0\x05D1\x05D2\x05D3", 1.0f);
        // An embedding cuts a word where its level changes, and a cut is no
        // place to end a line: the word overflows its 100px box whole.
        layout::TextRun const* const before_run = run_of(U"aaaaaaaa");
        layout::TextRun const* const inside_run = run_of(U"bbbbbbbb");
        layout::TextRun const* const after_run = run_of(U"cccccccc");
        CHECK(before_run && inside_run && after_run);
        if (before_run && inside_run && after_run) {
            CHECK_EQ(inside_run->baseline_y, before_run->baseline_y);
            CHECK_EQ(after_run->baseline_y, before_run->baseline_y);
            CHECK_EQ(inside_run->x, 81.0f);
            CHECK_EQ(after_run->x, 161.0f);
        }
        // An override on the block holds everything in it to the block's
        // direction: the Hebrew in its written order, and the Latin of a
        // right-to-left block reversed from the right edge.
        x_of(U"\x05D4\x05D5", 1.0f);
        x_of(U"yy", 31.0f);
        x_of(U"ji", 251.0f);
        x_of(U"hg", 281.0f);
        // isolate-override is an isolate to the text around it and an
        // override within, so the Hebrew in the span keeps its written order.
        x_of(U"\x05D6\x05D7", 51.0f);
        x_of(U"mn", 81.0f);
        // plaintext on an inline box: an isolate reading the way its first
        // strong character does — the Hebrew — whatever `direction` says, so
        // the Latin after it inside the box is drawn to its left.
        x_of(U"op", 1.0f);
        x_of(U"\x05D9\x05D8", 31.0f);
        // HTML's user-agent rules: a bdo is an isolate-override, so its
        // Latin reads right to left, word order and letters both; an element
        // with a dir attribute is an isolate, so the digits after a
        // right-to-left span read on in the paragraph's direction instead of
        // joining its run; a bdi takes the direction of its first strong
        // character, the Hebrew here, so its Latin is drawn to the left.
        x_of(U"vu", 21.0f);
        x_of(U"ts", 51.0f);
        x_of(U"wx", 81.0f);
        x_of(U"\x05DA", 1.0f);
        x_of(U"12", 21.0f);
        x_of(U"ab", 1.0f);
        x_of(U"\x05DB", 31.0f);
        x_of(U"cd", 51.0f);
        for (layout::TextRun const* const run : runs) {
            for (char32_t const ch : run->text)
                CHECK(!(ch == 0x200E || ch == 0x200F || (ch >= 0x202A && ch <= 0x202E) || (ch >= 0x2066 && ch <= 0x2069)));
        }
    }

    // --- Soft hyphens ------------------------------------------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // A line may end after a soft hyphen, and one that does ends with a
        // hyphen, which has to fit: where it would not, the line ends at the
        // place before, and with no place before it the hyphen overflows.
        // The hyphen wears the style of the soft hyphen it stands for.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { width: 51px }
</style></head><body>
  <div>12 4&shy;xx</div>
  <div>12 56&shy;yy</div>
  <div>34567&shy;zz</div>
  <div style="hyphens: none">89 0&shy;ww</div>
  <div style="hyphenate-character: '='">ab c&shy;vv</div>
  <div style="width: 0">de<span>&shy;</span>uu</div>
  <div id="narrow" style="width: min-content">fgh&shy;ij</div>
  <div style="word-break: auto-phrase">12 4&shy;tt</div>
  <div>sss&shy;rr<span style="position: absolute">q</span>pp</div>
  <div style="word-break: auto-phrase; width: 0">oo&shy;nn</div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const run_of = [&](std::u32string_view text) -> layout::TextRun const* {
            for (layout::TextRun const* const run : runs) {
                if (run->text == text)
                    return run;
            }
            return nullptr;
        };
        // `text` starts at x, `lines` lines below where `from` stands.
        auto const at = [&](std::u32string_view text, float x, std::u32string_view from, float lines) {
            layout::TextRun const* const run = run_of(text);
            layout::TextRun const* const origin = run_of(from);
            CHECK(run != nullptr);
            CHECK(origin != nullptr);
            if (run && origin) {
                CHECK_EQ(run->x, x);
                CHECK_EQ(run->baseline_y, origin->baseline_y + 20.0f * lines);
            }
        };
        // "12 4-" fits the 51px line with its hyphen.
        at(U"4\x2010", 30.0f, U"4\x2010", 0);
        at(U"xx", 0.0f, U"4\x2010", 1);
        // "12 56-" would not, so the line ends at the space and nothing is
        // hyphenated.
        at(U"56", 0.0f, U"xx", 2);
        at(U"yy", 20.0f, U"56", 0);
        // With no place before it, the hyphen overflows.
        at(U"34567\x2010", 0.0f, U"yy", 1);
        at(U"zz", 0.0f, U"34567\x2010", 1);
        // hyphens: none offers no break at the soft hyphen, which draws
        // nothing: "0ww" moves down whole.
        at(U"0ww", 0.0f, U"zz", 2);
        // hyphenate-character names what the line ends with.
        at(U"c=", 30.0f, U"0ww", 1);
        at(U"vv", 0.0f, U"c=", 1);
        // The hyphen of a soft hyphen inside a span is the span's.
        at(U"\x2010", 20.0f, U"vv", 1);
        at(U"uu", 0.0f, U"\x2010", 1);
        if (layout::TextRun const* const hyphen = run_of(U"\x2010"))
            CHECK(hyphen->element && hyphen->element->local_name() == "span");
        // The narrowest line holds a hyphenated piece with its hyphen.
        std::function<layout::Fragment const*(layout::Fragment const&)> find_narrow
            = [&](layout::Fragment const& f) -> layout::Fragment const* {
            if (f.element) {
                dom::Attr const* const attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == "narrow")
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* const found = find_narrow(child))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment const* const narrow = find_narrow(page.result.root);
        CHECK(narrow != nullptr);
        if (narrow)
            CHECK_EQ(narrow->width, 40.0f);
        at(U"fgh\x2010", 0.0f, U"uu", 1);
        at(U"ij", 0.0f, U"fgh\x2010", 1);
        // word-break: auto-phrase suppresses hyphenation: "4tt" moves down
        // whole, as under hyphens: none.
        at(U"4tt", 0.0f, U"ij", 2);
        // A line backs up past a box out of the flow to the soft hyphen
        // before it, rather than ending where no line may end.
        at(U"sss\x2010", 0.0f, U"4tt", 1);
        at(U"rr", 0.0f, U"sss\x2010", 1);
        at(U"pp", 20.0f, U"rr", 0);
        // auto-phrase gives the soft hyphens back when the word cannot fit
        // a whole line without them.
        at(U"oo\x2010", 0.0f, U"pp", 1);
        at(U"nn", 0.0f, U"oo\x2010", 1);
        for (layout::TextRun const* const run : runs)
            CHECK(run->text.find(char32_t { 0x00AD }) == std::u32string::npos);
    }

    // --- text-transform: math-auto -----------------------------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // A text node of one character is drawn as its mathematical italic
        // form (h's lives among the Letterlike Symbols); a longer one, or a
        // character with no italic form, is drawn as written.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  .math { text-transform: math-auto }
</style></head><body>
  <div class="math">x</div>
  <div class="math">h</div>
  <div class="math">xy</div>
  <div class="math">&#x2202;</div>
  <div class="math">1</div>
  <div>z</div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        std::vector<std::u32string> texts;
        for (layout::TextRun const* const run : runs)
            texts.push_back(run->text);
        std::vector<std::u32string> const expected { U"\x1D465", U"\x210E", U"xy", U"\x1D715", U"1", U"z" };
        CHECK(texts == expected);
    }

    // --- The edges of inline boxes in bidirectional text ------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // CSS 2.1 §8.6: a box's margin, border and padding sit at the ends of
        // its content in visual order — its opening side where its own
        // direction starts — whichever way the text inside was reordered.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { width: 300px }
</style></head><body>
  <div dir="ltr"><span style="border-left: 3px solid">&#x5D0;&#x5D1;</span> cd</div>
  <div dir="ltr"><span style="border-right: 4px solid">&#x5D2;&#x5D3;</span> ef</div>
  <div dir="rtl"><span id="rbox" dir="rtl" style="border-left: 2px solid; margin-left: 5px">&#x5D4;</span></div>
  <div dir="ltr"><span id="nbox" style="direction: rtl; padding-left: 6px; background: gray">gh</span></div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        auto const x_of = [&](std::u32string_view text, float expected) {
            for (layout::TextRun const* const run : runs) {
                if (run->text == text) {
                    CHECK_EQ(run->x, expected);
                    return;
                }
            }
            CHECK(false);
        };
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            if (f.element) {
                dom::Attr const* const attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id)
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* const found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        // A left-to-right box around right-to-left text: its left border
        // before the text, its right border after it.
        x_of(U"\x05D1\x05D0", 3.0f);
        x_of(U"cd", 33.0f);
        x_of(U"\x05D3\x05D2", 0.0f);
        x_of(U"ef", 34.0f);
        // A right-to-left box closes on its left: its margin and border there
        // stand left of its letter, at the start of the right-aligned line.
        x_of(U"\x05D4", 290.0f);
        layout::Fragment const* const rbox = find_box(page.result.root, "rbox");
        CHECK(rbox != nullptr);
        if (rbox) {
            CHECK_EQ(rbox->x, 288.0f);
            CHECK_EQ(rbox->width, 12.0f);
        }
        // With nothing reordered, a right-to-left box's left padding is still
        // on its left.
        x_of(U"gh", 6.0f);
        layout::Fragment const* const nbox = find_box(page.result.root, "nbox");
        CHECK(nbox != nullptr);
        if (nbox) {
            CHECK_EQ(nbox->x, 0.0f);
            CHECK_EQ(nbox->width, 26.0f);
        }
    }

    // --- Lowercasing a final sigma -----------------------------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // SpecialCasing.txt's Final_Sigma: a capital sigma at the end of a
        // word lowercases to \u03C2, one anywhere else (a word's start, its
        // middle, or alone) to \u03C3. An apostrophe inside the word is looked
        // past, and so is a mark.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { text-transform: lowercase }
</style></head><body>
  <div>&#x39F;&#x394;&#x3A5;&#x3A3;&#x3A3;&#x395;&#x3A5;&#x3A3;</div>
  <div>&#x3A3;</div>
  <div>&#x391;&#x3A3;'&#x3A3;</div>
  <div>&#x391;&#x3A3;&#x301;</div>
</body></html>)HTML", 400);
        std::vector<layout::TextRun const*> runs;
        collect(page.result.root, runs);
        std::vector<std::u32string> texts;
        for (layout::TextRun const* const run : runs)
            texts.push_back(run->text);
        std::vector<std::u32string> const expected {
            U"\u03BF\u03B4\u03C5\u03C3\u03C3\u03B5\u03C5\u03C2", U"\u03C3", U"\u03B1\u03C3'\u03C2", U"\u03B1\u03C2\u0301"
        };
        CHECK(texts == expected);
    }

    // --- A box can be sized by its own content ---------------------------------
    {
        text::FontManager::instance().set_system_fonts(false);
        // Fixed pitch at 16px: "one two three" is 130 across and its widest
        // unbreakable piece is "three" at 50, inside a 400-wide container.
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  .wrap { width: 400px }
  .wrap > div { border: 0 }
</style></head><body><div class="wrap">
  <div id="a" style="width: min-content">one two three</div>
  <div id="b" style="width: max-content">one two three</div>
  <div id="c" style="width: fit-content">one two three</div>
  <div id="d" style="width: fit-content">one two three four five six seven eight nine ten</div>
  <div id="e" style="width: fit-content; margin-left: auto; margin-right: auto">one two three</div>
  <div id="f" style="float: left; width: min-content">one two three</div>
  <div id="g" style="max-width: min-content">one two three</div>
  <div id="h" style="display: flex"><div id="i" style="flex-basis: min-content">one two three</div></div>
</div></body></html>)HTML", 400);
        std::vector<layout::Fragment const*> boxes;
        std::function<void(layout::Fragment const&)> walk = [&](layout::Fragment const& fragment) {
            boxes.push_back(&fragment);
            for (layout::Fragment const& child : fragment.children)
                walk(child);
        };
        walk(page.result.root);
        auto const box_of = [&](std::string_view id) -> layout::Fragment const* {
            for (layout::Fragment const* const box : boxes) {
                dom::Attr const* const attribute
                    = box->element ? box->element->find_attribute("id") : nullptr;
                if (attribute && attribute->value == id)
                    return box;
            }
            return nullptr;
        };
        auto const width_of = [&](std::string_view id, float expected) {
            layout::Fragment const* const box = box_of(id);
            if (CHECK(box))
                CHECK_EQ(box->width, expected);
        };
        width_of("a", 50.0f); // the widest word it cannot break
        width_of("b", 130.0f); // everything on one line
        width_of("c", 130.0f); // fits, so max-content
        width_of("d", 400.0f); // does not fit, so the room it has
        width_of("f", 50.0f); // a float takes the keyword too
        width_of("g", 50.0f); // a bound written as a keyword binds
        width_of("i", 50.0f); // and so does a flex base size
        // A content-sized block is no longer filling its container, so auto
        // margins centre it.
        if (layout::Fragment const* const centred = box_of("e"))
            CHECK_EQ(centred->x, 135.0f);
    }

    // --- The fragment-tree check --------------------------------------------
    // A check that never fires is not a check. These build the three faults
    // by hand and see each one named, and then a sound tree and see nothing.
    {
        auto document = html::parse_document(std::string_view(
            R"(<!doctype html><html><body><div id="one">x</div><div id="two">y</div></body></html>)"));
        css::StyleMap const styles = css::resolve_styles(*document);
        layout::LayoutResult const sound = layout::layout_document(*document, styles, 400);
        CHECK(layout::check_fragments(sound).empty());

        // The same element twice, at the same coordinates, which is what no
        // reference picture can ever show.
        layout::LayoutResult twice = layout::layout_document(*document, styles, 400);
        layout::Fragment const* found = nullptr;
        std::function<void(layout::Fragment const&)> first_div = [&](layout::Fragment const& box) {
            if (!found && box.element && box.element->local_name() == "div")
                found = &box;
            for (layout::Fragment const& child : box.children)
                first_div(child);
        };
        first_div(twice.root);
        if (CHECK(found)) {
            twice.root.children.push_back(*found);
            CHECK_EQ(layout::check_fragments(twice).size(), std::size_t { 1 });
        }

        layout::LayoutResult nan_box = layout::layout_document(*document, styles, 400);
        nan_box.root.children.front().x = std::numeric_limits<float>::quiet_NaN();
        CHECK(!layout::check_fragments(nan_box).empty());

        layout::LayoutResult negative = layout::layout_document(*document, styles, 400);
        negative.root.children.front().width = -1;
        CHECK(!layout::check_fragments(negative).empty());
    }

    // Boxes that scroll: how far each can be moved, and what moving one
    // does to what is inside it. A box whose content fits can be moved
    // nowhere, `clip` scrolls not at all, and the end padding is part of
    // what a reader can reach.
    {
        Page page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { width: 100px; height: 50px; border: 5px solid black; padding: 10px }
  #auto { overflow: auto } #fits { overflow: auto } #clip { overflow: clip }
  #across { overflow: auto } #none { }
  .tall, .fits, .wide { border: 0; padding: 0 }
  .tall { width: 40px; height: 200px } .fits { width: 20px; height: 10px }
  .wide { width: 400px; height: 10px }
</style></head><body>
  <div id="auto"><div class="tall"></div></div>
  <div id="fits"><div class="fits"></div></div>
  <div id="clip"><div class="tall"></div></div>
  <div id="across"><div class="wide"></div></div>
  <div id="none"><div class="tall"></div></div>
</body></html>)HTML", 400);
        std::function<layout::Fragment*(layout::Fragment&, std::string_view)> find_box
            = [&](layout::Fragment& f, std::string_view id) -> layout::Fragment* {
            if (f.element) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id && f.style)
                    return &f;
            }
            for (layout::Fragment& child : f.children) {
                if (layout::Fragment* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment* automatic = find_box(page.result.root, "auto");
        layout::Fragment* fits = find_box(page.result.root, "fits");
        layout::Fragment* clip = find_box(page.result.root, "clip");
        layout::Fragment* across = find_box(page.result.root, "across");
        layout::Fragment* none = find_box(page.result.root, "none");
        if (CHECK(automatic && fits && clip && across && none)) {
            // The scrollport is the 120x70 padding box. 200 tall from the
            // content's top edge reaches 215 past the box's own top, the
            // port ends at 75, and 10 px of end padding comes after the
            // content: 150 to reach, and nothing across.
            CHECK_EQ(automatic->scroll_range_y, 150.0f);
            CHECK_EQ(automatic->scroll_range_x, 0.0f);
            CHECK_EQ(fits->scroll_range_y, 0.0f);
            CHECK_EQ(clip->scroll_range_y, 0.0f); // clip holds content in, and nothing moves
            CHECK_EQ(across->scroll_range_x, 300.0f); // 400 wide from 15, the port ends at 125
            CHECK_EQ(none->scroll_range_y, 0.0f); // it does not clip, so it reaches nothing

            // Moving one takes what is inside it and leaves the box where
            // it stands, and moving it back puts everything as it was.
            float const box_y = automatic->y;
            float const inside_y = automatic->children.front().y;
            layout::ScrollOffsets want;
            layout::ScrollOffsets applied;
            want[automatic->element] = layout::ScrollOffset { 0, 60 };
            layout::apply_scroll(page.result.root, want, applied);
            CHECK_EQ(automatic->y, box_y);
            CHECK_EQ(automatic->children.front().y, inside_y - 60.0f);
            // An offset past what there is to reach is held at the edge.
            want[automatic->element] = layout::ScrollOffset { 0, 9999 };
            layout::apply_scroll(page.result.root, want, applied);
            CHECK_EQ(automatic->children.front().y, inside_y - 150.0f);
            want[automatic->element] = layout::ScrollOffset { 0, 0 };
            layout::apply_scroll(page.result.root, want, applied);
            CHECK_EQ(automatic->children.front().y, inside_y);
            CHECK(layout::check_fragments(page.result).empty());
        }
    }

    {
        // The page's own scroll on the fragments: a fixed box moves down
        // the page by as much as the page is scrolled, so the painter's
        // translation of the whole page leaves it at the viewport; a box
        // that sticks is stuck again against the viewport where it now
        // stands and comes back to its flow position when the viewport
        // does; and one inside a box that scrolls sticks against that
        // box's scrollport as the content moves under it, the length of
        // the content.
        Page page;
        page.document = html::parse_document(R"HTML(<!doctype html>
<html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  #bar { position: fixed; top: 0; left: 0; width: 100px; height: 20px }
  #head { position: sticky; top: 0; height: 20px }
  #pane { height: 100px; overflow: auto }
  #inner { position: sticky; top: 10px; height: 20px }
  .tall { height: 1000px }
</style></head><body>
  <div id="bar"></div>
  <div style="height: 100px"></div>
  <div id="head"></div>
  <div id="pane"><div style="height: 30px"></div><div id="inner"></div><div class="tall"></div></div>
  <div class="tall"></div>
</body></html>)HTML");
        page.styles = css::resolve_styles(*page.document);
        page.result = layout::layout_document(*page.document, page.styles, 400, nullptr, nullptr, 300);
        std::function<layout::Fragment*(layout::Fragment&, std::string_view)> find_box
            = [&](layout::Fragment& f, std::string_view id) -> layout::Fragment* {
            if (f.element) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id && f.style)
                    return &f;
            }
            for (layout::Fragment& child : f.children) {
                if (layout::Fragment* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment* bar = find_box(page.result.root, "bar");
        layout::Fragment* head = find_box(page.result.root, "head");
        layout::Fragment* pane = find_box(page.result.root, "pane");
        layout::Fragment* inner = find_box(page.result.root, "inner");
        if (CHECK(bar && head && pane && inner)) {
            CHECK_EQ(bar->y, 0.0f);
            CHECK_EQ(head->y, 100.0f);
            CHECK_EQ(pane->y, 120.0f);
            CHECK_EQ(inner->y, 150.0f); // 10 below the pane's top is already satisfied
            layout::ScrollOffsets box_scrolls;
            layout::ScrollOffsets box_applied;
            layout::ScrollOffset applied;
            // 150 down: the bar follows, the heading's flow position is
            // above the viewport's top so it is held there, and the pane's
            // heading answers to the pane, which has not moved.
            layout::apply_page_scroll(page.result, 400, 300, layout::ScrollOffset { 0, 150 }, applied, &box_applied);
            CHECK_EQ(bar->y, 150.0f);
            CHECK_EQ(head->y, 150.0f);
            CHECK_EQ(head->sticky_dy, 50.0f);
            CHECK_EQ(inner->y, 150.0f);
            // 50 down: the heading's own place, 100, is inside the viewport
            // again, so it goes back there.
            layout::apply_page_scroll(page.result, 400, 300, layout::ScrollOffset { 0, 50 }, applied, &box_applied);
            CHECK_EQ(bar->y, 50.0f);
            CHECK_EQ(head->y, 100.0f);
            CHECK_EQ(head->sticky_dy, 0.0f);
            layout::apply_page_scroll(page.result, 400, 300, layout::ScrollOffset {}, applied, &box_applied);
            CHECK_EQ(bar->y, 0.0f);
            CHECK_EQ(head->y, 100.0f);
            // The pane scrolled 60: its heading's flow position comes up
            // to 90, above the scrollport's top plus its offset, 130, so
            // it is stuck there; scrolled to the pane's far end, 950, it
            // is still there — the containing block is the whole of the
            // pane's content, not the part in view.
            box_scrolls[pane->element] = layout::ScrollOffset { 0, 60 };
            layout::apply_scroll(page.result.root, box_scrolls, box_applied);
            layout::apply_page_scroll(page.result, 400, 300, layout::ScrollOffset {}, applied, &box_applied);
            CHECK_EQ(inner->y, 130.0f);
            box_scrolls[pane->element] = layout::ScrollOffset { 0, 9999 };
            layout::apply_scroll(page.result.root, box_scrolls, box_applied);
            layout::apply_page_scroll(page.result, 400, 300, layout::ScrollOffset {}, applied, &box_applied);
            CHECK_EQ(pane->scroll_range_y, 950.0f);
            CHECK_EQ(inner->y, 130.0f);
            box_scrolls[pane->element] = layout::ScrollOffset {};
            layout::apply_scroll(page.result.root, box_scrolls, box_applied);
            layout::apply_page_scroll(page.result, 400, 300, layout::ScrollOffset {}, applied, &box_applied);
            CHECK_EQ(inner->y, 150.0f);
            CHECK_EQ(inner->sticky_dy, 0.0f);
            CHECK(layout::check_fragments(page.result).empty());
        }
    }

    // A box placed by an anchor inside a box that scrolls follows the
    // anchor as that box is scrolled (css-anchor-position-1 §3.4), is not
    // shown once the scroller leaves none of the anchor in view
    // (position-visibility: anchors-visible), and comes back with it. A box
    // that asks its anchor nothing in an axis is not moved along it.
    {
        Page page = lay_out("<style>body{margin:0}#cb{position:relative;width:300px;height:300px}"
                            "#pane{width:200px;height:100px;overflow:scroll}"
                            "#anchor{anchor-name:--a;width:50px;height:50px;margin-top:40px}#fill{height:500px}"
                            ".tip{position:absolute;position-anchor:--a;width:20px;height:20px}"
                            "#below{top:anchor(bottom);left:anchor(right)}#beside{left:anchor(right);top:10px}</style>"
                            "<div id=cb><div id=pane><div id=anchor></div><div id=fill></div></div>"
                            "<div id=below class=tip></div><div id=beside class=tip></div></div>",
            400);
        std::function<layout::Fragment*(layout::Fragment&, std::string_view)> find_box
            = [&](layout::Fragment& f, std::string_view id) -> layout::Fragment* {
            if (f.element) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id && f.style)
                    return &f;
            }
            for (layout::Fragment& child : f.children) {
                if (layout::Fragment* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment* pane = find_box(page.result.root, "pane");
        layout::Fragment* anchor = find_box(page.result.root, "anchor");
        layout::Fragment* below = find_box(page.result.root, "below");
        layout::Fragment* beside = find_box(page.result.root, "beside");
        if (CHECK(pane && anchor && below && beside)) {
            CHECK_EQ(below->y, 90.0f);
            CHECK_EQ(below->x, 50.0f);
            CHECK_EQ(beside->y, 10.0f);
            CHECK(!below->anchor_hidden);
            layout::ScrollOffsets scrolls;
            layout::ScrollOffsets applied;
            scrolls[pane->element] = layout::ScrollOffset { 0, 30 };
            layout::apply_scroll(page.result.root, scrolls, applied);
            CHECK_EQ(anchor->y, 10.0f);
            CHECK_EQ(below->y, 60.0f); // with the anchor
            CHECK_EQ(beside->y, 10.0f); // its top asks no anchor
            CHECK(!below->anchor_hidden);
            scrolls[pane->element] = layout::ScrollOffset { 0, 200 };
            layout::apply_scroll(page.result.root, scrolls, applied);
            CHECK_EQ(below->y, -110.0f);
            CHECK(below->anchor_hidden); // the anchor is out of the pane's view
            CHECK(beside->anchor_hidden);
            scrolls[pane->element] = layout::ScrollOffset {};
            layout::apply_scroll(page.result.root, scrolls, applied);
            CHECK_EQ(below->y, 90.0f);
            CHECK(!below->anchor_hidden);
        }
    }

    // display: contents (CSS Display 3 §2.5): the element has no box, and
    // its children are laid out as its parent's — in block flow at the
    // parent's corner, not inside the element's border and padding, and in
    // a flex container as items beside the container's own children. The
    // fragment check names a box made in such an element's style, and the
    // painter's hit test answers with the child, never the element.
    {
        Page page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  .gone { display: contents; border: 10px solid red; padding: 20px; margin: 30px; width: 500px }
  .flex { display: flex }
  .item { width: 50px; height: 10px }
</style></head><body><div id="wrap" style="width: 300px"><div class="gone" id="c"><div id="a" style="height: 10px"></div><div id="b" style="height: 10px"></div></div></div><div class="flex" id="f"><div class="gone" id="fc"><div class="item" id="i1"></div><div class="item" id="i2"></div></div><div class="item" id="i3"></div></div></body></html>)HTML", 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_box
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            if (f.element) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id)
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find_box(child, id))
                    return found;
            }
            return nullptr;
        };
        CHECK(find_box(page.result.root, "c") == nullptr);
        CHECK(find_box(page.result.root, "fc") == nullptr);
        layout::Fragment const* const a = find_box(page.result.root, "a");
        layout::Fragment const* const b = find_box(page.result.root, "b");
        if (CHECK(a && b)) {
            CHECK_EQ(a->x, 0.0f);
            CHECK_EQ(a->y, 0.0f);
            CHECK_EQ(a->width, 300.0f);
            CHECK_EQ(b->y, 10.0f);
        }
        layout::Fragment const* const i1 = find_box(page.result.root, "i1");
        layout::Fragment const* const i2 = find_box(page.result.root, "i2");
        layout::Fragment const* const i3 = find_box(page.result.root, "i3");
        if (CHECK(i1 && i2 && i3)) {
            CHECK_EQ(i1->x, 0.0f);
            CHECK_EQ(i2->x, 50.0f);
            CHECK_EQ(i3->x, 100.0f);
            CHECK_EQ(i1->y, 20.0f);
            CHECK_EQ(i2->y, 20.0f);
            CHECK_EQ(i3->y, 20.0f);
        }
        if (std::optional<paint::PointHit> const hit = paint::hit_test(page.result.root, 5, 5); CHECK(hit)) {
            dom::Attr const* const id = hit->element ? hit->element->find_attribute("id") : nullptr;
            CHECK(id && id->value == "a");
        }
        CHECK(layout::check_fragments(page.result).empty());

        // The check's positive control: a box in the contents element's own
        // style is exactly what must never be made, and it is named.
        dom::Element const* contents = nullptr;
        for (auto const& [element, style] : page.styles) {
            dom::Attr const* const id = element->find_attribute("id");
            if (id && id->value == "c")
                contents = element;
        }
        if (CHECK(contents)) {
            CHECK(page.styles.at(contents).display == css::Display::Contents);
            layout::LayoutResult planted = layout::layout_document(*page.document, page.styles, 400);
            layout::Fragment wrong;
            wrong.element = contents;
            wrong.style = &page.styles.at(contents);
            planted.root.children.push_back(wrong);
            CHECK_EQ(layout::check_fragments(planted).size(), std::size_t { 1 });
        }
    }

    // --- A generated box that is absolutely positioned takes nothing from the flow --
    // A button's ::before with position: absolute (a hover pill under an
    // icon, as a video player draws one) is laid out out of flow, placed
    // from its offsets; the icon after it stays where it was, not a line
    // lower. The same for an inline context's ::before.
    {
        constexpr std::string_view html = R"(<!doctype html>
<html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 32px }
  .bar { display: flex; height: 40px }
  button { border: none; padding: 0; width: 48px; height: 40px; position: relative; line-height: 32px; font: inherit }
  #b::before { content: ""; position: absolute; display: block; top: 50%; left: 50%;
               transform: translate(-50%, -50%); width: 40px; height: 32px }
  .icon { display: inline-block; width: 18px; height: 18px; padding: 7px }
  #p { position: relative; height: 60px }
  #p::before { content: ""; position: absolute; left: 10px; top: 10px; width: 20px; height: 20px }
</style></head><body>
<div class=bar><button id=a><span id=ia class=icon></span></button><button id=b><span id=ib class=icon></span></button></div>
<p id=p><span id=t>text</span></p>
</body></html>)";
        Page const page = lay_out(html, 300);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            if (f.element && !f.out_of_flow) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id)
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find(child, id))
                    return found;
            }
            return nullptr;
        };
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find_generated
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            if (f.element && f.out_of_flow) {
                dom::Attr const* attribute = f.element->find_attribute("id");
                if (attribute && attribute->value == id)
                    return &f;
            }
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find_generated(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment const* const a = find(page.result.root, "a");
        layout::Fragment const* const ia = find(page.result.root, "ia");
        layout::Fragment const* const b = find(page.result.root, "b");
        layout::Fragment const* const ib = find(page.result.root, "ib");
        layout::Fragment const* const pill = find_generated(page.result.root, "b");
        if (CHECK(a && ia && b && ib && pill)) {
            CHECK_EQ(ib->y - b->y, ia->y - a->y); // the icon sits where it does without the pill
            CHECK_EQ(ib->x - b->x, ia->x - a->x);
            CHECK(pill->out_of_flow);
            CHECK_EQ(pill->width, 40.0f);
            CHECK_EQ(pill->height, 32.0f);
            CHECK_EQ(pill->x - b->x, 4.0f); // centred by its offsets and its translation
            CHECK_EQ(pill->y - b->y, 4.0f);
        }
        layout::Fragment const* const p = find(page.result.root, "p");
        layout::Fragment const* const mark = find_generated(page.result.root, "p");
        std::vector<layout::TextRun const*> runs;
        if (p)
            collect(*p, runs);
        if (CHECK(p && mark && runs.size() == 1)) {
            CHECK(mark->out_of_flow);
            CHECK_EQ(mark->x - p->x, 10.0f);
            CHECK_EQ(mark->y - p->y, 10.0f);
            CHECK_EQ(runs[0]->x - p->x, 0.0f); // the text starts at the paragraph's edge, not after the box
            CHECK(runs[0]->baseline_y < p->y + 40); // and on the first line, not a line lower
        }
    }

    // --- An absolutely positioned child takes no room in a flex container ---------
    // css-flexbox-1 §4.1: it is no flex item. A container sized by its
    // content — a tooltip's host around its trigger, the popup standing
    // absolutely inside it, through a display: contents wrapper as a
    // component writes it — is as wide as the trigger alone.
    {
        constexpr std::string_view html = R"(<!doctype html>
<html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  .row { display: flex; width: 300px }
  .host { display: flex; justify-content: center }
  .trigger { width: 40px; height: 40px }
  .wrap { display: contents }
  .popup { position: absolute; width: 170px; height: 30px }
</style></head><body>
<div class=row><div class=host id=plain><div class=trigger></div></div>
<div class=host id=direct><div class=trigger></div><div class=popup></div></div>
<div class=host id=wrapped><div class=trigger></div><div class=wrap><div class=popup></div></div></div></div>
</body></html>)";
        Page const page = lay_out(html, 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            dom::Attr const* const attribute = f.element ? f.element->find_attribute("id") : nullptr;
            if (attribute && attribute->value == id)
                return &f;
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find(child, id))
                    return found;
            }
            return nullptr;
        };
        layout::Fragment const* const plain = find(page.result.root, "plain");
        layout::Fragment const* const direct = find(page.result.root, "direct");
        layout::Fragment const* const wrapped = find(page.result.root, "wrapped");
        if (CHECK(plain && direct && wrapped)) {
            CHECK_EQ(plain->width, 40.0f);
            CHECK_EQ(direct->width, 40.0f);
            CHECK_EQ(wrapped->width, 40.0f);
            CHECK_EQ(direct->x, 40.0f);
            CHECK_EQ(wrapped->x, 80.0f);
        }
    }

    // --- text-overflow: ellipsis ends an overflowing line in an ellipsis ----------
    // css-overflow-3 §7.1 is about what is painted, and nothing else: the
    // lines stay whole in the layout — to be measured, pointed at, selected
    // and scrolled — and a block that clips along its lines is only marked
    // as one whose lines end in an ellipsis. What shows is read off the
    // painting: each case is painted beside the same line written out by
    // hand, and the two rows have to be the same pixels. Each letter of the
    // test face is 10 px wide at 16 px.
    {
        constexpr std::string_view html = R"(<!doctype html>
<html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  div { width: 100px; height: 20px; white-space: nowrap; overflow: hidden }
  .cut { text-overflow: ellipsis }
  s { display: inline-block; width: 30px; height: 10px; background: green; text-decoration: none }
  p { margin: 0 }
</style></head><body>
<div id=long class=cut>abcdefghijklmnopqrstuvwxyz</div>
<div>abcdefghi…</div>
<div id=fits class=cut>abcdefghij</div>
<div>abcdefghij</div>
<div id=spans class=cut>abcd<b>efgh</b><i>ijklmnop</i><u>qrstuvwxyz</u></div>
<div>abcd<b>efgh</b><i>i</i>…</div>
<div id=rtl class=cut dir=rtl>abcdefghijklmnopqrstuvwxyz</div>
<div style="text-align: right">…rstuvwxyz</div>
<div id=box class=cut>ab<s></s>cdefghijkl</div>
<div>ab<s></s>cdef…</div>
<div id=boxcut class=cut>abcdefg<s></s>hij</div>
<div>abcdefg…</div>
<div id=first class=cut style="width: 15px">abc</div>
<div style="width: 15px">a…</div>
<div id=mixed class=cut style="height: 40px">abcdefghijklmnop<p>abcdefghijklmnop</p></div>
<div style="height: 40px">abcdefghi…<p>abcdefghijklmnop</p></div>
<div id=scrolled class=cut>abcdefghijklmnopqrstuvwxyz</div>
<div>fghijklmn…</div>
<div id=end class=cut>abcdefghijklmnopqrstuvwxyz</div>
<div>qrstuvwxyz</div>
<div id=layer class=cut>abcd<a style="opacity: 0.5">efghijklmnop</a></div>
<div>abcd<a style="opacity: 0.5">efghi</a>…</div>
<div id=visible style="overflow: visible; text-overflow: ellipsis">abcdefghijklmnopqrstuvwxyz</div>
<div id=clip style="text-overflow: clip">abcdefghijklmnopqrstuvwxyz</div>
<div id=edited class=cut contenteditable>abcdefghijklmnopqrstuvwxyz</div>
</body></html>)";
        Page page = lay_out(html, 400);
        std::function<layout::Fragment*(layout::Fragment&, std::string_view)> find
            = [&](layout::Fragment& f, std::string_view id) -> layout::Fragment* {
            dom::Attr const* const attribute = f.element ? f.element->find_attribute("id") : nullptr;
            if (attribute && attribute->value == id)
                return &f;
            for (layout::Fragment& child : f.children) {
                if (layout::Fragment* found = find(child, id))
                    return found;
            }
            return nullptr;
        };
        auto const text_of = [&](std::string_view id) {
            std::u32string text;
            if (layout::Fragment const* const box = find(page.result.root, id)) {
                std::vector<layout::TextRun const*> runs;
                collect(*box, runs);
                for (layout::TextRun const* run : runs)
                    text += run->text;
            }
            return text;
        };
        // Layout cuts nothing, and marks the blocks whose lines the painter ends.
        for (std::string_view const id : { "long", "rtl", "scrolled", "end", "visible", "clip" })
            CHECK(text_of(id) == U"abcdefghijklmnopqrstuvwxyz");
        CHECK(text_of("spans") == U"abcdefghijklmnopqrstuvwxyz");
        for (std::string_view const id : { "long", "fits", "spans", "rtl", "box", "first", "mixed", "layer" }) {
            layout::Fragment const* const box = find(page.result.root, id);
            if (!CHECK(box != nullptr))
                continue;
            if (CHECK(box->elision.has_value())) {
                CHECK_EQ(box->elision->left, 0.0f);
                CHECK_EQ(box->elision->right, id == "first" ? 15.0f : 100.0f);
            }
        }
        for (std::string_view const id : { "visible", "clip" }) {
            layout::Fragment const* const box = find(page.result.root, id);
            if (CHECK(box != nullptr))
                CHECK(!box->elision.has_value());
        }
        if (layout::Fragment const* const box = find(page.result.root, "long"); CHECK(box != nullptr)) {
            if (CHECK_EQ(box->lines.size(), std::size_t { 1 })) {
                CHECK_EQ(box->lines[0].left_inset, 0.0f);
                CHECK_EQ(box->lines[0].right_inset, 0.0f);
                CHECK(box->lines[0].baseline > box->y && box->lines[0].baseline < box->y + 20);
            }
        }
        // The two boxes moved by a script or a reader: halfway, and to the end.
        layout::ScrollOffsets offsets;
        layout::ScrollOffsets applied;
        if (layout::Fragment const* const box = find(page.result.root, "scrolled"); CHECK(box != nullptr)) {
            CHECK_EQ(box->scroll_range_x, 160.0f);
            offsets[box->element] = layout::ScrollOffset { 50, 0 };
        }
        if (layout::Fragment const* const box = find(page.result.root, "end"); CHECK(box != nullptr))
            offsets[box->element] = layout::ScrollOffset { 160, 0 };
        layout::apply_scroll(page.result.root, offsets, applied);
        Bitmap canvas(400, static_cast<int>(page.result.page_height + 0.5f), Color::rgb(255, 255, 255));
        paint::paint_page(canvas, page.result);
        // Whether the box named and the one written after it show the same.
        auto const same_as_next = [&](std::string_view id, int height = 20) {
            layout::Fragment const* const box = find(page.result.root, id);
            if (!box)
                return false;
            int const top = static_cast<int>(box->y);
            bool ink = false;
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < 120; ++x) {
                    Color const here = canvas.pixel(x, top + y);
                    if (!(here == canvas.pixel(x, top + height + y)))
                        return false;
                    ink = ink || !(here == Color::rgb(255, 255, 255));
                }
            }
            return ink; // two blank rows would agree about nothing
        };
        // Ten letters fit in 100 px; nine and the ellipsis do too.
        CHECK(same_as_next("long"));
        CHECK(same_as_next("fits"));
        // Across inline boxes the ellipsis is the block's own: upright, and
        // not underlined, whatever the words it stands for were.
        CHECK(same_as_next("spans"));
        // Right to left the line runs out at the left: the ellipsis is there.
        CHECK(same_as_next("rtl"));
        // An atomic inline that fits stays; one the ellipsis needs the room
        // of goes whole, and the ellipsis stands where it began.
        CHECK(same_as_next("box"));
        CHECK(same_as_next("boxcut"));
        // The first character of a line is clipped, never taken away: the
        // ellipsis follows it and is clipped with it.
        CHECK(same_as_next("first"));
        // The lines between a block's block children are its own; the
        // children's are theirs.
        CHECK(same_as_next("mixed", 40));
        // Moved content is ended where it now stands, and shows whole once
        // its end has come into view.
        CHECK(same_as_next("scrolled"));
        CHECK(same_as_next("end"));
        // An inline box painted as a layer of its own gives up its words too.
        CHECK(same_as_next("layer"));
        // A box being edited shows what is typed: no ellipsis while the
        // focus is in it, and one again once the focus has gone.
        if (dom::Element const* const edited = find(page.result.root, "edited") ? find(page.result.root, "edited")->element : nullptr;
            CHECK(edited != nullptr)) {
            CHECK(find(page.result.root, "edited")->elision.has_value());
            page.document->set_focused(edited, false);
            page.result = layout::layout_document(*page.document, page.styles, 400);
            if (layout::Fragment const* const box = find(page.result.root, "edited"); CHECK(box != nullptr))
                CHECK(!box->elision.has_value());
            if (layout::Fragment const* const box = find(page.result.root, "long"); CHECK(box != nullptr))
                CHECK(box->elision.has_value());
            page.document->set_focused(nullptr, false);
            page.result = layout::layout_document(*page.document, page.styles, 400);
            if (layout::Fragment const* const box = find(page.result.root, "edited"); CHECK(box != nullptr))
                CHECK(box->elision.has_value());
        }
    }

    // --- Positioned boxes paint in tree order, in the flow and out of it ----------
    // CSS 2.1 Appendix E: within a z-index level the positioned boxes of a
    // stacking context are painted in tree order. A box out of the flow is
    // kept under its containing block, after what that block holds in the
    // flow, so the order has to come from where its element stands: a box
    // laid over its parent and written first is under the positioned box
    // written after it. What is painted on top is what answers the pointer.
    {
        constexpr std::string_view html = R"(<!doctype html>
<html><head><style>
  body { margin: 0 }
  .frame { position: relative; width: 40px; height: 40px }
  .abs { position: absolute; left: 0; top: 0; width: 40px; height: 40px; background: rgb(255, 0, 0) }
  .rel { position: relative; width: 40px; height: 40px; background: rgb(0, 128, 0) }
  p { margin: 0 }
</style></head><body>
<div class=frame><div id=a1 class=abs></div><div id=r1 class=rel></div></div>
<div class=frame><div id=r2 class=rel></div><div id=a2 class=abs></div></div>
<div class=frame><div><p><span id=a3 class=abs></span></p></div><div id=r3 class=rel></div></div>
<div class=frame><div id=r4 class=rel></div><div><p><span id=a4 class=abs></span></p></div></div>
<div class=frame><div id=a5 class=abs style="z-index: 1"></div><div id=r5 class=rel></div></div>
<div class=frame><div id=a6 class=abs></div><div id=r6 class=rel style="z-index: -1"></div></div>
<div class=frame><div id=a7 class=abs></div><div class=rel style="background: none"><div id=r7 class=rel></div></div></div>
</body></html>)";
        Page const page = lay_out(html, 200);
        Bitmap canvas(200, static_cast<int>(page.result.page_height + 0.5f), Color::rgb(255, 255, 255));
        paint::paint_page(canvas, page.result);
        Color const red = Color::rgb(255, 0, 0);
        Color const green = Color::rgb(0, 128, 0);
        struct Row {
            int index;
            Color shown;
            std::string_view on_top;
        };
        for (Row const& row : { Row { 0, green, "r1" }, Row { 1, red, "a2" }, Row { 2, green, "r3" }, Row { 3, red, "a4" },
                 Row { 4, red, "a5" }, Row { 5, red, "a6" }, Row { 6, green, "r7" } }) {
            int const y = row.index * 40 + 20;
            CHECK(canvas.pixel(20, y) == row.shown);
            std::optional<paint::PointHit> const hit = paint::hit_test(page.result.root, 20, static_cast<float>(y));
            dom::Attr const* const id = hit && hit->element ? hit->element->find_attribute("id") : nullptr;
            CHECK(id != nullptr && id->value == row.on_top);
        }
    }

    // --- A generated block's percentage height is of the box it is in -------------
    // CSS 2.1 §10.5: a percentage height is of the containing block's
    // height when that does not depend on content — a written height, or
    // the one an absolutely positioned box gets from its top and bottom.
    // A ::before drawn as a one-pixel line the height of its box is how a
    // page rules a thread of replies; in a box as tall as its content the
    // percentage is `auto`, and an empty box has no height.
    {
        constexpr std::string_view html = R"(<!doctype html>
<html><head><style>
  body { margin: 0 }
  .frame { position: relative; width: 100px; height: 100px }
  #given { height: 60px }
  #inset { position: absolute; top: 10px; bottom: 10px; left: 0; width: 20px }
  #given::before, #inset::before, #loose::before, #capped::after { content: ''; display: block; width: 1px; height: 50% }
  #inset::before { height: 100% }
  #capped { height: 80px }
  #capped::after { height: 100%; max-height: 25% }
</style></head><body>
<div id=given></div>
<div class=frame><div id=inset></div></div>
<div id=loose></div>
<div id=capped></div>
</body></html>)";
        Page const page = lay_out(html, 200);
        auto const generated_height = [&](std::string_view id) -> float {
            float height = -1;
            std::function<void(layout::Fragment const&)> walk = [&](layout::Fragment const& f) {
                dom::Attr const* const attribute = f.element ? f.element->find_attribute("id") : nullptr;
                if (attribute && attribute->value == id) {
                    // The generated box is a box of the same element inside its own.
                    for (layout::Fragment const& child : f.children) {
                        if (child.element == f.element)
                            height = child.height;
                    }
                    return;
                }
                for (layout::Fragment const& child : f.children)
                    walk(child);
            };
            walk(page.result.root);
            return height;
        };
        CHECK_EQ(generated_height("given"), 30.0f);
        CHECK_EQ(generated_height("inset"), 80.0f);
        CHECK_EQ(generated_height("loose"), 0.0f);
        CHECK_EQ(generated_height("capped"), 20.0f);
    }

    // --- An element's ::before and ::after are each placed when out of the flow ----
    // Both are boxes of the one element. Placed by element alone, the second
    // took the first one's place and a corner piece drawn by ::before went
    // missing wherever the same box also had an ::after laid over it.
    {
        constexpr std::string_view html = R"(<!doctype html>
<html><head><style>
  body { margin: 0 }
  #both { position: relative; width: 200px; height: 40px }
  #both::before { content: ''; position: absolute; left: 30px; top: 0; width: 28px; height: 16px }
  #both::after { content: ''; position: absolute; left: 0; right: 0; top: 16px; bottom: 0 }
</style></head><body><div id=both>text</div></body></html>)";
        Page const page = lay_out(html, 300);
        std::vector<layout::Fragment const*> placed;
        std::function<void(layout::Fragment const&)> walk = [&](layout::Fragment const& f) {
            if (f.out_of_flow)
                placed.push_back(&f);
            for (layout::Fragment const& child : f.children)
                walk(child);
        };
        walk(page.result.root);
        if (CHECK_EQ(placed.size(), std::size_t { 2 })) {
            CHECK_EQ(placed[0]->x, 30.0f);
            CHECK_EQ(placed[0]->width, 28.0f);
            CHECK_EQ(placed[0]->height, 16.0f);
            CHECK_EQ(placed[1]->x, 0.0f);
            CHECK_EQ(placed[1]->y, 16.0f);
            CHECK_EQ(placed[1]->width, 200.0f);
            CHECK_EQ(placed[1]->height, 24.0f);
        }
        CHECK(layout::check_fragments(page.result).empty());
    }

    // --- A flex or grid container's generated boxes out of the flow are no items --
    // css-flexbox-1 §4.1, css-grid-2 §9: an absolutely positioned child of
    // the container does not take part in its layout, and a ::before or
    // ::after is a child like any other. Laid out as an item, the overlay
    // a button draws with `::before { position: absolute; inset: 0 }`
    // pushed the button's own content aside.
    {
        constexpr std::string_view html = R"(<!doctype html>
<html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  .box { position: relative; width: 200px; height: 40px }
  .box::before { content: ''; position: absolute; left: -16px; top: 0; width: 24px; height: 16px }
  .box::after { content: ''; position: absolute; left: 0; top: 0; right: 0; bottom: 0 }
  #flex { display: flex; margin-left: 40px }
  #grid { display: grid; margin-left: 40px }
  #sized { display: inline-flex; position: relative }
  #sized::before { content: 'wide wide wide'; position: absolute; left: 0; top: 0 }
</style></head><body>
<div id=flex class=box><div id=fi>item</div></div>
<div id=grid class=box><div id=gi>item</div></div>
<div id=sized><span id=si>ab</span></div>
</body></html>)";
        Page const page = lay_out(html, 400);
        std::function<layout::Fragment const*(layout::Fragment const&, std::string_view)> find
            = [&](layout::Fragment const& f, std::string_view id) -> layout::Fragment const* {
            dom::Attr const* const attribute = f.element ? f.element->find_attribute("id") : nullptr;
            // The element's own box: a generated one carries the element too.
            if (attribute && attribute->value == id && !f.out_of_flow)
                return &f;
            for (layout::Fragment const& child : f.children) {
                if (layout::Fragment const* found = find(child, id))
                    return found;
            }
            return nullptr;
        };
        for (std::string_view const id : { "flex", "grid" }) {
            layout::Fragment const* const box = find(page.result.root, id);
            if (!CHECK(box != nullptr))
                continue;
            // The item starts where the container's content does.
            layout::Fragment const* const item = find(*box, id == "flex" ? "fi" : "gi");
            if (CHECK(item != nullptr)) {
                CHECK_EQ(item->x, 40.0f);
                CHECK_EQ(item->y, box->y);
            }
            // And the two generated boxes are placed against the container.
            std::vector<layout::Fragment const*> placed;
            for (layout::Fragment const& child : box->children) {
                if (child.out_of_flow)
                    placed.push_back(&child);
            }
            if (CHECK_EQ(placed.size(), std::size_t { 2 })) {
                CHECK_EQ(placed[0]->x, 24.0f);
                CHECK_EQ(placed[0]->width, 24.0f);
                CHECK_EQ(placed[0]->height, 16.0f);
                CHECK_EQ(placed[1]->x, 40.0f);
                CHECK_EQ(placed[1]->width, 200.0f);
                CHECK_EQ(placed[1]->height, 40.0f);
            }
        }
        // Nor do they count in the width a container shrinks to: two letters.
        if (layout::Fragment const* const sized = find(page.result.root, "sized"); CHECK(sized != nullptr))
            CHECK_EQ(sized->width, 20.0f);
        CHECK(layout::check_fragments(page.result).empty());
    }

    // --- What a box that scrolls can be moved to ----------------------------------
    // Content that starts at the right or at the bottom is scrolled back from
    // there; an axis that is only clipped never scrolls; what lies wholly past
    // the edge the content starts at, or has no size, is out of reach.
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0 }
  .s { width: 100px; height: 100px; overflow: scroll }
  .s > div { width: 300px; height: 250px }
</style></head><body>
<div id=ltr class=s><div></div></div>
<div id=rtl class=s style="direction: rtl"><div></div></div>
<div id=up class=s style="display: flex; flex-direction: column-reverse"><div style="flex: none"></div></div>
<div id=one class=s style="overflow-x: clip"><div></div></div>
<div id=away class=s><div style="width: 100px; height: 100px; transform: translate(400px, -400px)"></div></div>
<div id=back class=s><div style="position: relative; top: -1000px; width: 0; margin-bottom: 50px"></div></div>
<div id=empty class=s><div style="width: 0; height: 0; position: relative; left: 500px"></div></div>
</body></html>)HTML",
            400);
        auto const reach = [&](char const* id, float least_x, float range_x, float least_y, float range_y) {
            layout::Fragment const* const box = find(page.result.root, id);
            if (!CHECK(box != nullptr))
                return;
            CHECK_EQ(box->scroll_least_x, least_x);
            CHECK_EQ(box->scroll_range_x, range_x);
            CHECK_EQ(box->scroll_least_y, least_y);
            CHECK_EQ(box->scroll_range_y, range_y);
        };
        reach("ltr", 0, 200, 0, 150);
        reach("rtl", -200, 0, 0, 150);
        reach("up", 0, 200, -150, 0);
        reach("one", 0, 0, 0, 150);
        reach("away", 0, 0, 0, 0);
        reach("back", 0, 0, 0, 200); // where it stood in the flow still counts
        reach("empty", 0, 0, 0, 0);
    }

    // --- A column's items shrink to what they hold --------------------------------
    // The automatic minimum is the content's height, not the written one, and
    // nothing at all for an item that scrolls down the column.
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0 }
  .c { display: flex; flex-direction: column; height: 100px }
</style></head><body>
<div class=c><div id=tall style="height: 300px"><div style="height: 40px"></div></div></div>
<div class=c><div id=held style="height: 300px"><div style="height: 160px"></div></div></div>
<div class=c><div id=pane style="overflow: auto"><div style="height: 160px"></div></div></div>
</body></html>)HTML",
            400);
        for (auto const& [id, height] : { std::pair { "tall", 100.0f }, std::pair { "held", 160.0f }, std::pair { "pane", 100.0f } }) {
            layout::Fragment const* const box = find(page.result.root, id);
            if (CHECK(box != nullptr))
                CHECK_EQ(box->height, height);
        }
    }

    // --- An isolate keeps its place in a right-to-left line -----------------------
    // Latin text, then an isolate: the isolate stands to the left of it, whole.
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px }
</style></head><body>
<div id=d dir=rtl style="width: 200px"><span>abc</span><bdi>xyz</bdi></div>
</body></html>)HTML",
            400);
        if (layout::Fragment const* const box = find(page.result.root, "d"); CHECK(box != nullptr)) {
            std::optional<float> plain;
            std::optional<float> apart;
            for (layout::TextRun const& run : box->runs) {
                if (run.text == U"abc")
                    plain = run.x;
                if (run.text == U"xyz")
                    apart = run.x;
            }
            CHECK(plain && apart && *apart < *plain);
        }
    }

    // --- A field nobody is typing in scrolls its text -----------------------------
    // The whole value is one line, cut off at the end of the text area; it
    // stands where text-align says while it fits.
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono" }
  input { font: 20px "Sashfold Mono"; box-sizing: border-box; width: 100px; border: 0; padding: 0 10px }
</style></head><body>
<input id=long value="abcdefghijklmnopqrst"><input id=back dir=rtl value="abcdefghijklmnopqrst">
<input id=short value="ab" style="text-align: right"><input id=hint placeholder="abcdefghijklmnopqrst">
</body></html>)HTML",
            400);
        if (layout::Fragment const* const box = find(page.result.root, "long"); CHECK(box != nullptr && box->control)) {
            CHECK(box->control->scrolls);
            CHECK(box->scroll_range_x > 0);
            CHECK_EQ(box->scroll_least_x, 0.0f);
            CHECK(box->runs.size() == 1 && box->runs[0].text.size() == 20);
        }
        if (layout::Fragment const* const box = find(page.result.root, "back"); CHECK(box != nullptr)) {
            CHECK_EQ(box->scroll_range_x, 0.0f);
            CHECK(box->scroll_least_x < 0);
        }
        if (layout::Fragment const* const box = find(page.result.root, "short"); CHECK(box != nullptr && box->runs.size() == 1))
            CHECK(std::abs(box->runs[0].x + box->runs[0].width - (box->x + 90)) < 0.1f);
        if (layout::Fragment const* const box = find(page.result.root, "hint"); CHECK(box != nullptr && box->control)) {
            CHECK(!box->control->scrolls);
            CHECK(box->control->text_inset.has_value());
        }
    }

    // --- A line clamp ends its box at the last line it keeps ----------------------
    // The form pages write (-webkit-box, vertical, -webkit-line-clamp, overflow
    // hidden): the box is as tall as the lines it keeps, the last of them ends
    // in an ellipsis, and what follows is left to the overflow; the standard
    // property discards it. Lines of an in-flow block inside count; a box
    // that keeps to its lines is not clamped, and an inline-block's own
    // lines are not the clamp's.
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  .w { overflow: hidden; display: -webkit-box; -webkit-box-orient: vertical; -webkit-line-clamp: 2; width: 300px }
  .s { line-clamp: 2; width: 300px }
  p { margin: 0 }
  .ib { display: inline-block }
</style></head><body>
<div id=a class=w>one<br>two<br>three<br>four</div>
<div id=b class=w>five<br>six</div>
<div id=c class=w><p>seven</p><p>eight</p><p>nine</p></div>
<div id=d class=s>ten<br>eleven<br>twelve</div>
<div id=e class=w><span class=ib>x1<br>x2<br>x3</span><br>last</div>
</body></html>)HTML", 400);
        auto const box = [&](std::string_view id) -> layout::Fragment const* {
            layout::Fragment const* found = nullptr;
            auto const walk = [&](auto const& self, layout::Fragment const& f) -> void {
                if (f.element) {
                    if (dom::Attr const* attribute = f.element->find_attribute("id"); attribute && attribute->value == id)
                        found = &f;
                }
                for (layout::Fragment const& child : f.children)
                    self(self, child);
            };
            walk(walk, page.result.root);
            return found;
        };
        auto const texts = [](layout::Fragment const* f) {
            std::vector<layout::TextRun const*> runs;
            if (f)
                collect(*f, runs);
            std::u32string all;
            for (layout::TextRun const* run : runs)
                all += run->text + U"|";
            return all;
        };
        layout::Fragment const* a = box("a");
        layout::Fragment const* b = box("b");
        layout::Fragment const* c = box("c");
        layout::Fragment const* d = box("d");
        layout::Fragment const* e = box("e");
        if (CHECK(a && b && c && d && e)) {
            CHECK_EQ(a->height, 40.0f);
            CHECK(texts(a) == U"one|two|\u2026|");
            CHECK_EQ(b->height, 40.0f); // two lines of two: nothing cut, no ellipsis
            CHECK(texts(b) == U"five|six|");
            CHECK_EQ(c->height, 40.0f);
            CHECK(texts(c) == U"seven|eight|\u2026|");
            CHECK_EQ(d->height, 40.0f);
            CHECK(texts(d) == U"ten|eleven|\u2026|"); // the standard property discards the rest
            CHECK_EQ(e->height, 80.0f); // the inline-block is one line of the box, whatever is inside it
        }
    }

    // --- A box sized to its own text holds it on one line -------------------------
    // The row a list of links is made of: a flex item that shrinks to its
    // text, inside another, beside an icon and a gap, far from the page's
    // left edge. Its width is the text's own, back from a sum and a
    // difference of floats; a letter spacing in thousandths of an em makes
    // every width a fraction. No text, spacing or place may send the last
    // word to a second line.
    {
        std::string rows;
        int row_count = 0;
        for (int spacing = 1; spacing <= 12; ++spacing) {
            for (int digits = 3; digits <= 9; ++digits) {
                rows += "<li><a><span class=l><span class=i></span><span class=t><span class=n>r/name</span>"
                        "<span class=c style='letter-spacing: -0.0"
                    + std::string(spacing < 10 ? "0" : "") + std::to_string(spacing) // thousandths of an em
                    + "em'>" + std::string(static_cast<std::size_t>(digits), '7') + " members</span></span></span>"
                      "<span class=r></span></a></li>";
                ++row_count;
            }
        }
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono" }
  ul { width: 284px; padding: 0; margin: 110px 0 0 956.3px }
  li { list-style: none }
  a { display: flex; justify-content: space-between; padding: 4px 16px; gap: 8px }
  .l { display: flex; align-items: center; gap: 8px; min-width: 0; flex-shrink: 1 }
  .i { display: flex; flex-shrink: 0; width: 32px; height: 32px }
  .t { display: flex; flex-direction: column; justify-content: center; min-width: 0; flex-shrink: 1; padding: 6px 0 }
  .n { font-size: 14px; line-height: 20px; display: block; white-space: nowrap; overflow: hidden }
  .c { font-size: 12px; line-height: 16px }
  .r { display: flex; flex-shrink: 0 }
</style></head><body><ul>)HTML" + rows + "</ul></body></html>", 1280);
        int seen = 0;
        int wrapped = 0;
        auto const walk = [&](auto const& self, layout::Fragment const& f) -> void {
            if (f.element && f.element->local_name() == "li") {
                ++seen;
                if (f.height != 56.0f)
                    ++wrapped;
            }
            for (layout::Fragment const& child : f.children)
                self(self, child);
        };
        walk(walk, page.result.root);
        CHECK_EQ(seen, row_count);
        CHECK_EQ(wrapped, 0);
    }

    // --- Columns (css-multicol-1) -------------------------------------------------
    // Six lines in three balanced columns stand two to a column, side by side
    // at the column width and gap; a spanner stands across the box between
    // two rows of columns; the rules are drawn between columns that hold
    // content; break-before: column starts a column; a block taller than
    // its column is cut into pieces that each fill their column.
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><head><style>
  body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
  .m { columns: 3; column-gap: 30px; width: 300px; column-rule: 2px solid red }
  p { margin: 0 }
  h2 { column-span: all; margin: 0; height: 10px }
  .tall { height: 120px; background: blue }
</style></head><body>
<div id=a class=m>l1<br>l2<br>l3<br>l4<br>l5<br>l6</div>
<div id=b class=m><p>p1</p><p>p2</p><p>p3</p><h2 id=s></h2><p>q1</p><p>q2</p></div>
<div id=c class=m><p>r1</p><p style="break-before: column">r2</p></div>
<div id=d class=m><div id=t class=tall></div></div>
</body></html>)HTML", 400);
        std::vector<layout::Fragment const*> boxes;
        std::function<void(layout::Fragment const&, std::string_view)> find;
        auto const by_id = [&](std::string_view id) {
            boxes.clear();
            find = [&](layout::Fragment const& f, std::string_view want) {
                if (f.element) {
                    if (dom::Attr const* attribute = f.element->find_attribute("id"); attribute && attribute->value == want)
                        boxes.push_back(&f);
                }
                for (layout::Fragment const& child : f.children)
                    find(child, want);
            };
            find(page.result.root, id);
            return boxes;
        };
        auto const runs_of = [](layout::Fragment const* f) {
            std::vector<layout::TextRun const*> runs;
            collect(*f, runs);
            return runs;
        };
        // 300 wide, 3 columns, 30 gaps: columns 80 wide at x 0, 110, 220.
        layout::Fragment const* a = by_id("a").front();
        CHECK_EQ(a->height, 40.0f);
        std::vector<float> xs;
        for (layout::TextRun const* run : runs_of(a))
            xs.push_back(run->x);
        CHECK_EQ(xs.size(), std::size_t { 6 });
        if (xs.size() == 6) {
            CHECK_EQ(xs[0], 0.0f);
            CHECK_EQ(xs[2], 110.0f);
            CHECK_EQ(xs[4], 220.0f);
        }
        CHECK_EQ(a->column_rules.size(), std::size_t { 2 });
        if (a->column_rules.size() == 2)
            CHECK_EQ(a->column_rules[0].x, 95.0f);
        // Three paragraphs, one to a column, then the spanner across, then a row of two.
        layout::Fragment const* b = by_id("b").front();
        layout::Fragment const* spanner = by_id("s").front();
        CHECK_EQ(spanner->width, 300.0f);
        CHECK_EQ(spanner->y, b->y + 20.0f);
        CHECK_EQ(b->height, 20.0f + 10.0f + 20.0f);
        // A forced break: r2 tops the second column.
        layout::Fragment const* c = by_id("c").front();
        std::vector<layout::TextRun const*> const c_runs = runs_of(c);
        CHECK_EQ(c_runs.size(), std::size_t { 2 });
        if (c_runs.size() == 2) {
            CHECK_EQ(c_runs[1]->x, 110.0f);
            CHECK_EQ(c_runs[1]->baseline_y, c_runs[0]->baseline_y);
        }
        // A 120px block balanced over three columns: three 40px pieces.
        std::vector<layout::Fragment const*> const pieces = by_id("t");
        CHECK_EQ(pieces.size(), std::size_t { 3 });
        if (pieces.size() == 3) {
            CHECK_EQ(pieces[1]->x, pieces[0]->x + 110.0f);
            CHECK_EQ(pieces[2]->height, 40.0f);
            CHECK(pieces[2]->slice.has_value());
        }
        CHECK(layout::check_fragments(page.result).empty());
    }

    // --- A <br> between blocks is a line ------------------------------------------
    // Alone between two blocks it makes an empty line of the block's line
    // height, and a float after it starts on the line below it.
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><body style="margin: 0">
<div id=a style="width: 100px; line-height: 25px"><div style="height: 10px"></div>
<br>
<div style="height: 10px"></div></div>
<div id=b style="width: 100px; line-height: 25px"><div style="height: 25px"></div>
<br>
<div id=f style="float: left; width: 100%; height: 25px"></div>
x</div>
</body></html>)HTML", 400);
        layout::Fragment const* a = nullptr;
        layout::Fragment const* f = nullptr;
        layout::Fragment const* b = nullptr;
        auto const walk = [&](auto const& self, layout::Fragment const& at) -> void {
            if (at.element) {
                if (dom::Attr const* attribute = at.element->find_attribute("id")) {
                    if (attribute->value == "a")
                        a = &at;
                    if (attribute->value == "b")
                        b = &at;
                    if (attribute->value == "f")
                        f = &at;
                }
            }
            for (layout::Fragment const& child : at.children)
                self(self, child);
        };
        walk(walk, page.result.root);
        if (CHECK(a && b && f)) {
            CHECK_EQ(a->height, 45.0f);
            CHECK_EQ(f->y, b->y + 50.0f);
            CHECK_EQ(b->height, 100.0f);
        }
    }

    // --- Flex, grid and table boxes break across columns -------------------------
    // Two 120px flex items side by side, in two balanced columns: each is cut
    // at 60 into two pieces, the second in the next column; a table's rows
    // break between rows.
    {
        Page const page = lay_out(R"HTML(<!doctype html><html><body style="margin: 0">
<div style="columns: 2; column-gap: 0; width: 200px">
  <div style="display: flex"><div id=i style="width: 40px; height: 120px"></div><div id=j style="width: 40px; height: 120px"></div></div>
</div>
<div id=t style="columns: 2; column-gap: 0; width: 200px">
  <table style="border-spacing: 0"><tr id=r1><td style="height: 30px; padding: 0"></td></tr><tr id=r2><td style="height: 30px; padding: 0"></td></tr></table>
</div>
</body></html>)HTML", 400);
        std::vector<layout::Fragment const*> found;
        auto const by_id = [&](std::string_view id) {
            found.clear();
            auto const walk = [&](auto const& self, layout::Fragment const& at) -> void {
                if (at.element) {
                    if (dom::Attr const* attribute = at.element->find_attribute("id"); attribute && attribute->value == id)
                        found.push_back(&at);
                }
                for (layout::Fragment const& child : at.children)
                    self(self, child);
            };
            walk(walk, page.result.root);
            return found;
        };
        std::vector<layout::Fragment const*> const i = by_id("i");
        if (CHECK_EQ(i.size(), std::size_t { 2 })) {
            CHECK_EQ(i[0]->height, 60.0f);
            CHECK_EQ(i[1]->x, i[0]->x + 100.0f);
        }
        CHECK_EQ(by_id("j").size(), std::size_t { 2 });
        layout::Fragment const* const r1 = by_id("r1").front();
        layout::Fragment const* const r2 = by_id("r2").front();
        CHECK_EQ(r2->x, r1->x + 100.0f);
        CHECK_EQ(r2->y, r1->y);
        CHECK(layout::check_fragments(page.result).empty());
    }

    // --- Boxes kept from one layout of a page to the next -----------------
    // A block in the flow is laid out again from what it was only when no
    // float stands beside it: here the float grows (its text changed, the
    // block's did not), and the lines beside it must wrap around the float
    // as it is now. A page without a float lays out the same, kept or not.
    for (bool const with_float : { true, false }) {
        std::string const html = std::string(R"(<!doctype html><html><head><style>
  body { font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px; margin: 0 }
  #f { float: left; width: 80px }
</style></head><body>)")
            + (with_float ? "<div id=\"f\">one</div>" : "<div id=\"f\">one</div><div style=\"clear: both\"></div>")
            + R"(<div id="a"><p>word word word word word word word word word word word word word word word word</p></div>
<div id="b"><p>more more more more more</p></div></body></html>)";
        auto document = html::parse_document(std::string_view(html));
        css::StyleMap const styles = css::resolve_styles(*document);
        layout::LayoutCache cache;
        document->advance_style_clock();
        layout::LayoutResult const first = layout::layout_document(*document, styles, 300, nullptr, nullptr, 0, 1, nullptr, nullptr, &cache);
        document->advance_style_clock();
        std::function<dom::Element*(dom::Node&)> const find_f = [&](dom::Node& node) -> dom::Element* {
            if (node.is_element()) {
                auto& element = static_cast<dom::Element&>(node);
                if (dom::Attr const* const id = element.find_attribute("id"); id && id->value == "f")
                    return &element;
            }
            for (dom::Node* child : node.children()) {
                if (dom::Element* const found = find_f(*child))
                    return found;
            }
            return nullptr;
        };
        dom::Element* const f = find_f(*document);
        CHECK(f != nullptr && !f->children().empty());
        if (!f || f->children().empty())
            continue;
        dom::Node* const text = f->children().front();
        static_cast<dom::Text*>(text)->data = "one two three four five six seven eight nine ten";
        text->mark_style_data();
        layout::LayoutResult const kept = layout::layout_document(*document, styles, 300, nullptr, nullptr, 0, 1, nullptr, nullptr, &cache);
        layout::LayoutResult const whole = layout::layout_document(*document, styles, 300);
        std::vector<layout::TextRun const*> kept_runs;
        std::vector<layout::TextRun const*> whole_runs;
        collect(kept.root, kept_runs);
        collect(whole.root, whole_runs);
        CHECK_EQ(kept_runs.size(), whole_runs.size());
        CHECK_EQ(kept.root.height, whole.root.height);
        std::size_t moved = 0;
        for (std::size_t i = 0; i < std::min(kept_runs.size(), whole_runs.size()); ++i) {
            if (kept_runs[i]->x != whole_runs[i]->x || kept_runs[i]->baseline_y != whole_runs[i]->baseline_y || kept_runs[i]->text != whole_runs[i]->text)
                ++moved;
        }
        CHECK_EQ(moved, std::size_t { 0 });
        static_cast<void>(first);
    }

    // --- The styles of boxes taken from an earlier layout -------------------
    // A table with collapsed borders has styles layout writes itself. A
    // layout that takes the table's boxes from an earlier one holds those
    // styles too: what kept the boxes may let go of them while the layout
    // is still shown (it crashed encyclopedia articles, scrolled). Every
    // style a layout's boxes point at is the page's or that layout's own.
    {
        auto document = html::parse_document(std::string_view(R"(<!doctype html><html><head><style>
  body { font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px; margin: 0 }
  table { border-collapse: collapse } td { border: 1px solid }
</style></head><body><div><p id="p">one</p><div style="display: flex"><div><table><tr><td>a</td><td>b</td></tr></table></div></div></div>
<div><table><tr><td>c</td></tr></table></div></body></html>)"));
        css::StyleMap const styles = css::resolve_styles(*document);
        std::function<dom::Text*(dom::Node&)> const first_words = [&](dom::Node& node) -> dom::Text* {
            if (node.is_element()) {
                if (dom::Attr const* const id = static_cast<dom::Element&>(node).find_attribute("id"); id && id->value == "p")
                    return static_cast<dom::Text*>(node.children().front());
            }
            for (dom::Node* child : node.children()) {
                if (dom::Text* const found = first_words(*child))
                    return found;
            }
            return nullptr;
        };
        dom::Text* const words = first_words(*document);
        CHECK(words != nullptr);
        auto const strangers = [&](layout::LayoutResult const& result) {
            std::vector<css::ComputedStyle const*> known;
            for (auto const& [element, style] : styles)
                known.push_back(&style);
            for (auto const& style : result.owned_styles)
                known.push_back(style.get());
            std::sort(known.begin(), known.end());
            int unknown = 0;
            std::function<void(layout::Fragment const&)> const look = [&](layout::Fragment const& box) {
                unknown += box.style != nullptr && !std::binary_search(known.begin(), known.end(), box.style);
                for (layout::Fragment const& child : box.children)
                    look(child);
            };
            look(result.root);
            return unknown;
        };
        layout::LayoutCache cache;
        std::vector<std::size_t> held;
        for (int turn = 0; turn < 6; ++turn) {
            document->advance_style_clock();
            if (words && turn > 0) {
                words->data = turn % 2 != 0 ? "one two" : "one";
                words->mark_style_data();
            }
            layout::LayoutResult const result = layout::layout_document(*document, styles, 300, nullptr, nullptr, 0, 1, nullptr, nullptr, &cache);
            CHECK_EQ(strangers(result), 0);
            held.push_back(result.owned_styles.size());
        }
        // And holding them does not add up from one layout to the next.
        CHECK(held.back() <= held[1]);
    }

    // --- Boxes that read a percentage of a height, and <button>s, kept -----
    // A flex row of a set height stretches its items, what is in them is
    // sized by percentages of those heights, and a <button> is a box like
    // any other: after a change elsewhere on the page the rows are taken
    // as the layout before laid them out, and the page comes out as a whole
    // layout makes it. What no mark on the tree says is asked again: which
    // button has the focus, and the height a percentage is taken of.
    {
        std::function<bool(layout::Fragment const&, layout::Fragment const&)> const same
            = [&](layout::Fragment const& a, layout::Fragment const& b) {
                  auto const far = [](float p, float q) { return std::fabs(p - q) > 0.01f; };
                  if (a.element != b.element || far(a.x, b.x) || far(a.y, b.y) || far(a.width, b.width) || far(a.height, b.height)
                      || a.runs.size() != b.runs.size() || a.children.size() != b.children.size()
                      || static_cast<bool>(a.control) != static_cast<bool>(b.control)
                      || (a.control && (a.control->focused != b.control->focused || far(a.control->x, b.control->x) || far(a.control->y, b.control->y))))
                      return false;
                  for (std::size_t i = 0; i < a.runs.size(); ++i) {
                      if (a.runs[i].text != b.runs[i].text || far(a.runs[i].x, b.runs[i].x) || far(a.runs[i].baseline_y, b.runs[i].baseline_y))
                          return false;
                  }
                  for (std::size_t i = 0; i < a.children.size(); ++i) {
                      if (!same(a.children[i], b.children[i]))
                          return false;
                  }
                  return true;
              };
        std::string rows;
        for (int i = 0; i < 40; ++i)
            rows += R"(<div class="row"><div class="grow"><div class="half">text</div><button>go</button></div>
<div class="grow"><div class="rel"><div class="abs"></div>words</div><button>stop</button></div></div>)";
        std::string const html = std::string(R"(<!doctype html><html><head><style>
  body { font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px; margin: 0 }
  .row { display: flex; height: 120px }
  .grow { flex: 1; display: flex; flex-direction: column }
  .half { height: 50%; min-height: 10% }
  .rel { position: relative; height: 80px }
  .abs { position: absolute; top: 10%; height: 50%; width: 20px }
</style></head><body><p id="p">one</p><div id="first" class="row"><div class="grow"><div class="half" id="h">text</div><button id="b1">go</button></div>
<div class="grow"><div class="rel"><div class="abs"></div>words</div><button id="b2">stop</button></div></div>)")
            + rows + "</body></html>";
        auto document = html::parse_document(std::string_view(html));
        css::StyleMap styles = css::resolve_styles(*document);
        std::function<dom::Element*(dom::Node&, std::string_view)> const with_id = [&](dom::Node& node, std::string_view id) -> dom::Element* {
            if (node.is_element()) {
                auto& element = static_cast<dom::Element&>(node);
                if (dom::Attr const* const attribute = element.find_attribute("id"); attribute && attribute->value == id)
                    return &element;
            }
            for (dom::Node* child : node.children()) {
                if (dom::Element* const found = with_id(*child, id))
                    return found;
            }
            return nullptr;
        };
        dom::Element* const p = with_id(*document, "p");
        dom::Element* const first = with_id(*document, "first");
        dom::Element* const h = with_id(*document, "h");
        dom::Element* const b1 = with_id(*document, "b1");
        dom::Element* const b2 = with_id(*document, "b2");
        CHECK(p && first && h && b1 && b2);
        if (p && first && h && b1 && b2) {
            auto const box_of = [](layout::LayoutResult const& result, dom::Element const* element) {
                layout::Fragment const* found = nullptr;
                std::function<void(layout::Fragment const&)> const look = [&](layout::Fragment const& at) {
                    if (at.element == element && !found)
                        found = &at;
                    for (layout::Fragment const& child : at.children)
                        look(child);
                };
                look(result.root);
                return found;
            };
            layout::ControlStates controls;
            controls.focused = b1;
            layout::LayoutCache cache;
            auto const kept_layout = [&] {
                return layout::layout_document(*document, styles, 600, nullptr, &controls, 0, 1, nullptr, nullptr, &cache);
            };
            auto const whole_layout = [&] { return layout::layout_document(*document, styles, 600, nullptr, &controls); };
            document->advance_style_clock();
            layout::LayoutResult const before = kept_layout();
            layout::LayoutCounts const at_first = layout::last_layout_counts();
            static_cast<void>(before);

            // A paragraph above the rows grows by a line: the 41 rows move
            // down and are taken, and only what is around the paragraph is
            // laid out.
            document->advance_style_clock();
            static_cast<dom::Text*>(p->children().front())->data
                = "one two three four five six seven eight nine ten eleven twelve thirteen fourteen fifteen sixteen seventeen";
            p->children().front()->mark_style_data();
            layout::LayoutResult const after_text = kept_layout();
            layout::LayoutCounts const after_text_counts = layout::last_layout_counts();
            CHECK(same(after_text.root, whole_layout().root));
            CHECK(after_text_counts.taken >= 41);
            CHECK(after_text_counts.laid_out <= 4);
            CHECK(at_first.laid_out > 200);
            if (layout::Fragment const* const box = box_of(after_text, b1))
                CHECK(box->control && box->control->focused);

            // The focus moves to the other button, which marks nothing: the
            // row that holds the two is laid out again, the others taken.
            document->advance_style_clock();
            controls.focused = b2;
            layout::LayoutResult const after_focus = kept_layout();
            layout::LayoutCounts const after_focus_counts = layout::last_layout_counts();
            CHECK(same(after_focus.root, whole_layout().root));
            CHECK(after_focus_counts.taken >= 40);
            layout::Fragment const* const left = box_of(after_focus, b1);
            layout::Fragment const* const right = box_of(after_focus, b2);
            if (CHECK(left && right && left->control && right->control)) {
                CHECK(!left->control->focused);
                CHECK(right->control->focused);
            }

            // The focus stays where it is: the row that holds it is taken
            // too, and nothing is laid out.
            document->advance_style_clock();
            layout::LayoutResult const unchanged = kept_layout();
            CHECK_EQ(layout::last_layout_counts().laid_out, std::uint64_t { 0 });
            CHECK(same(unchanged.root, whole_layout().root));

            // The focus leaves the page.
            document->advance_style_clock();
            controls.focused = nullptr;
            layout::LayoutResult const unfocused = kept_layout();
            CHECK(same(unfocused.root, whole_layout().root));
            if (layout::Fragment const* const box = box_of(unfocused, b2))
                CHECK(box->control && !box->control->focused);

            // The first row grows from 120px to 200px, as a restyle writes
            // it: the style where it is, and the element dropped from the
            // boxes kept. What is half its height follows.
            document->advance_style_clock();
            styles.at(first).height = css::LengthPercent::px(200);
            std::array<dom::Element const*, 1> const dropped { first };
            cache.drop(dropped);
            layout::LayoutResult const taller = kept_layout();
            CHECK(same(taller.root, whole_layout().root));
            if (layout::Fragment const* const half = box_of(taller, h))
                CHECK_EQ(half->height, 100.0f);
        }
    }

    // --- Boxes kept with the out-of-flow boxes that leave them ---------------
    // A flex item holds two absolutely positioned boxes and a fixed one, and
    // none of the three is placed by it: the box around the row places the
    // absolute ones, the viewport the fixed one. The item is taken as laid
    // out before all the same, and what it left for the boxes around it is
    // given to them again: each of the three stands where a layout that
    // keeps nothing puts it, also after the row has moved down the page.
    {
        std::string const html = R"(<!doctype html><html><head><style>
  body { font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px; margin: 0 }
  p { margin: 0 }
  #c { position: relative; width: 600px }
  .row { display: flex }
  .item { flex: 1 }
  .tall { height: 30px }
  #inset { position: absolute; right: 10px; top: 5px; width: 20px; height: 20px }
  #static { position: absolute; width: 10px; height: 10px }
  #fixed { position: fixed; left: 7px; top: 9px; width: 11px; height: 13px }
</style></head><body><p id="p">one</p>
<div id="c"><p id="r">top</p><div class="row"><div class="item" id="i1"><p id="q">left</p></div>
<div class="item" id="i2"><div class="tall"></div><div id="inset"></div><div id="static"></div><div id="fixed"></div><p>right</p></div></div></div>
</body></html>)";
        auto document = html::parse_document(std::string_view(html));
        css::StyleMap const styles = css::resolve_styles(*document);
        std::function<dom::Element*(dom::Node&, std::string_view)> const with_id = [&](dom::Node& node, std::string_view id) -> dom::Element* {
            if (node.is_element()) {
                auto& element = static_cast<dom::Element&>(node);
                if (dom::Attr const* const attribute = element.find_attribute("id"); attribute && attribute->value == id)
                    return &element;
            }
            for (dom::Node* child : node.children()) {
                if (dom::Element* const found = with_id(*child, id))
                    return found;
            }
            return nullptr;
        };
        auto const box_of = [](layout::LayoutResult const& result, dom::Element const* element) {
            layout::Fragment const* found = nullptr;
            std::function<void(layout::Fragment const&)> const look = [&](layout::Fragment const& at) {
                if (at.element == element && !found)
                    found = &at;
                for (layout::Fragment const& child : at.children)
                    look(child);
            };
            look(result.root);
            return found;
        };
        dom::Element* const p = with_id(*document, "p");
        dom::Element* const q = with_id(*document, "q");
        dom::Element* const r = with_id(*document, "r");
        dom::Element* const inset = with_id(*document, "inset");
        dom::Element* const unset = with_id(*document, "static");
        dom::Element* const fixed = with_id(*document, "fixed");
        dom::Element* const second = with_id(*document, "i2");
        CHECK(p && q && r && inset && unset && fixed && second);
        if (p && q && r && inset && unset && fixed && second) {
            layout::LayoutCache cache;
            // Where the three stand with the box around the row `down`
            // pixels down the page and the row `row_down` further: the inset
            // one against the right and top edges of the box around the row,
            // the one with no insets where it would have stood in the flow
            // (under the 30px block, at the item's left edge), the fixed one
            // against the viewport.
            auto const stand = [&](layout::LayoutResult const& result, float down, float row_down) {
                layout::Fragment const* const a = box_of(result, inset);
                layout::Fragment const* const b = box_of(result, unset);
                layout::Fragment const* const c = box_of(result, fixed);
                if (!CHECK(a && b && c))
                    return;
                CHECK_EQ(a->x, 570.0f);
                CHECK_EQ(a->y, down + 5.0f);
                CHECK_EQ(a->width, 20.0f);
                CHECK_EQ(b->x, 300.0f);
                CHECK_EQ(b->y, down + row_down + 30.0f);
                CHECK_EQ(b->height, 10.0f);
                CHECK_EQ(c->x, 7.0f);
                CHECK_EQ(c->y, 9.0f);
                CHECK_EQ(c->width, 11.0f);
            };
            document->advance_style_clock();
            layout::LayoutResult const before = layout::layout_document(*document, styles, 800, nullptr, nullptr, 600, 1, nullptr, nullptr, &cache);
            stand(before, 20, 20);

            // The words of the other item change: the row and the box around
            // it are laid out again, the item with the three in it is taken.
            // (As a page's turn goes: the change, then the restyle that
            // moves the document's clock on, then the layout.)
            static_cast<dom::Text*>(q->children().front())->data = "left again";
            q->children().front()->mark_style_data();
            document->advance_style_clock();
            layout::LayoutResult const after_words = layout::layout_document(*document, styles, 800, nullptr, nullptr, 600, 1, nullptr, nullptr, &cache);
            layout::LayoutCounts const after_words_counts = layout::last_layout_counts();
            stand(after_words, 20, 20);
            CHECK(after_words_counts.taken >= 1);
            layout::Fragment const* const item_then = box_of(before, second);
            layout::Fragment const* const item_now = box_of(after_words, second);
            if (CHECK(item_then && item_now))
                CHECK_EQ(item_now->children.size(), item_then->children.size());

            // The paragraph above grows to two lines: everything under it
            // stands 20px lower, the box with no insets with its flow, and
            // the fixed one where it was.
            static_cast<dom::Text*>(p->children().front())->data
                = "one two three four five six seven eight nine ten eleven twelve thirteen fourteen fifteen sixteen seventeen eighteen nineteen twenty";
            p->children().front()->mark_style_data();
            document->advance_style_clock();
            layout::LayoutResult const moved = layout::layout_document(*document, styles, 800, nullptr, nullptr, 600, 1, nullptr, nullptr, &cache);
            layout::LayoutCounts const moved_counts = layout::last_layout_counts();
            stand(moved, 40, 20);
            CHECK(moved_counts.taken >= 1);
            // Only the paragraph and what is around it: the box that holds
            // the row is taken whole, with the fixed box it leaves.
            CHECK(moved_counts.laid_out <= 3);

            // The paragraph over the row, inside the box around it, grows to
            // two lines: that box is laid out again and the row, taken as it
            // was, stands 20px lower in it. The box with no insets goes with
            // the row; the inset one stays against the box around.
            static_cast<dom::Text*>(r->children().front())->data
                = "top two three four five six seven eight nine ten eleven twelve thirteen";
            r->children().front()->mark_style_data();
            document->advance_style_clock();
            layout::LayoutResult const row_moved = layout::layout_document(*document, styles, 800, nullptr, nullptr, 600, 1, nullptr, nullptr, &cache);
            layout::LayoutCounts const row_moved_counts = layout::last_layout_counts();
            stand(row_moved, 40, 40);
            CHECK(row_moved_counts.taken >= 1);
        }
    }

    // --- Inline boxes that blocks break, and the order nested ones are made in.
    {
        manager.set_system_fonts(false);
        // Every fragment an element with the id made, in the order they
        // are painted (the tree's own order).
        auto const pieces_of = [](Page const& page, std::string_view id) {
            std::vector<layout::Fragment const*> found;
            std::function<void(layout::Fragment const&)> const look = [&](layout::Fragment const& box) {
                dom::Attr const* const attribute = box.element ? box.element->find_attribute("id") : nullptr;
                if (attribute && attribute->value == id)
                    found.push_back(&box);
                for (layout::Fragment const& child : box.children)
                    look(child);
            };
            look(page.result.root);
            return found;
        };
        auto const run_of = [](Page const& page, std::u32string_view text) -> layout::TextRun const* {
            std::vector<layout::TextRun const*> runs;
            collect(page.result.root, runs);
            for (layout::TextRun const* run : runs) {
                if (run->text == text)
                    return run;
            }
            return nullptr;
        };

        // CSS 2.1 §9.2.1.1: a box broken around two blocks has a piece
        // before them, one between and one after. Each wears the top and
        // bottom borders; only the first has the left one and only the
        // last the right one.
        Page const broken = lay_out("<!DOCTYPE html><body style='margin:0'>"
                                    "<span id=s style='border:3px solid blue'>one<div>two</div>three<div>four</div>five</span>",
            400);
        std::vector<layout::Fragment const*> const pieces = pieces_of(broken, "s");
        if (CHECK_EQ(pieces.size(), 3u)) {
            CHECK(!pieces[0]->open_left && pieces[0]->open_right);
            CHECK(pieces[1]->open_left && pieces[1]->open_right);
            CHECK(pieces[2]->open_left && !pieces[2]->open_right);
            layout::TextRun const* const three = run_of(broken, U"three");
            if (CHECK(three != nullptr)) {
                CHECK_EQ(pieces[1]->x, three->x);
                CHECK_EQ(pieces[1]->width, three->width);
                CHECK(pieces[1]->y < three->baseline_y && three->baseline_y < pieces[1]->y + pieces[1]->height);
            }
            CHECK(pieces[1]->style && pieces[1]->style->border_top.width == 3.0f
                && pieces[1]->style->border_bottom.width == 3.0f);
            CHECK(pieces[0]->y < pieces[1]->y && pieces[1]->y < pieces[2]->y);
        }

        // A piece after the block that takes several lines is one box a
        // line, each open on the sides the box carries on from.
        Page const wrapped = lay_out("<!DOCTYPE html><body style='margin:0'>"
                                     "<span id=s style='border:3px solid blue'>one<div>two</div>three four five six seven</span>",
            80);
        std::vector<layout::Fragment const*> const lines = pieces_of(wrapped, "s");
        if (CHECK(lines.size() >= 3)) {
            for (std::size_t i = 1; i + 1 < lines.size(); ++i)
                CHECK(lines[i]->open_left && lines[i]->open_right);
            CHECK(lines.back()->open_left && !lines.back()->open_right);
        }

        // A block-level generated box of the inline box's own breaks it as
        // a block child does: its text wears none of the box's borders.
        Page const generated = lay_out("<!DOCTYPE html><style>#g { border: 2px solid } #g::after { display: block; content: 'three' }"
                                       "</style><body style='margin:0'><span id=g>one</span>",
            400);
        layout::TextRun const* const one = run_of(generated, U"one");
        layout::TextRun const* const generated_three = run_of(generated, U"three");
        if (CHECK(one != nullptr) && CHECK(generated_three != nullptr)) {
            CHECK(generated_three->baseline_y > one->baseline_y);
            CHECK_EQ(generated_three->x, 0.0f);
            int around_text = 0;
            for (layout::Fragment const* piece : pieces_of(generated, "g")) {
                bool const bordered = piece->style && piece->style->border_top.width == 2.0f;
                bool const holds = piece->y < generated_three->baseline_y
                    && generated_three->baseline_y < piece->y + piece->height;
                around_text += bordered && holds && piece->width > 4.0f;
            }
            CHECK_EQ(around_text, 0);
        }

        // CSS 2.1 Appendix E: an inline box is painted after the one it is
        // inside, so the inner box's background and borders are on top.
        Page const nested = lay_out("<!DOCTYPE html><body style='margin:0'><span id=o style='background:yellow'>a"
                                    "<span id=i style='background:red'>x</span>b</span>"
                                    "<span id=o style='background:yellow'><span id=i style='background:red'>y</span></span>",
            400);
        std::vector<std::string> order;
        std::function<void(layout::Fragment const&)> const read = [&](layout::Fragment const& box) {
            dom::Attr const* const attribute = box.element ? box.element->find_attribute("id") : nullptr;
            if (attribute)
                order.push_back(attribute->value);
            for (layout::Fragment const& child : box.children)
                read(child);
        };
        read(nested.result.root);
        CHECK(order == (std::vector<std::string> { "o", "i", "o", "i" }));

        // A table's baseline is its first row's, also where the cell is an
        // anonymous one around a block: an inline-table sits on the line by
        // it, not by its bottom edge.
        Page const table = lay_out("<!DOCTYPE html><body style='margin:0'><div>x"
                                   "<div style='display:inline-table'><div style='padding-bottom:20px'>y</div></div></div>",
            400);
        layout::TextRun const* const x = run_of(table, U"x");
        layout::TextRun const* const y = run_of(table, U"y");
        if (CHECK(x != nullptr) && CHECK(y != nullptr))
            CHECK_EQ(x->baseline_y, y->baseline_y);

        // A negative text-indent can make the one long line shorter than a
        // piece on a line of its own; the widest line is never less than
        // the narrowest, so a shrink-to-fit box still holds that piece.
        Page const indented = lay_out("<!DOCTYPE html><style>i { display: inline-block; height: 10px }</style>"
                                      "<body style='margin:0; width:1px'>"
                                      "<div id=f style='float:left; text-indent:-36px'><i style='width:12px'></i>&#8203;"
                                      "<i style='width:36px'></i></div>",
            400);
        std::vector<layout::Fragment const*> const floated = pieces_of(indented, "f");
        if (CHECK_EQ(floated.size(), 1u))
            CHECK_EQ(floated[0]->width, 36.0f);

        // Box alignment (css-align-3). `at` reads the one box an id made.
        auto const at = [&](Page const& page, std::string_view id) -> layout::Fragment const* {
            std::vector<layout::Fragment const*> const found = pieces_of(page, id);
            return found.size() == 1 ? found[0] : nullptr;
        };
        // An absolutely positioned box between two offsets: a self-alignment
        // that names a place leaves it its fit-content size and puts it there
        // in the room the offsets leave (§6.1.2, §6.2.2).
        Page const aligned_abs = lay_out("<!DOCTYPE html><style>.cb { position: relative; width: 100px; height: 100px }"
                                    " .cb > div { position: absolute }</style><body style='margin:0'>"
                                    "<div class=cb><div id=a style='inset:0; justify-self:center; align-self:end'>"
                                    "<div style='width:30px; height:20px'></div></div></div>"
                                    "<div class=cb><div id=b style='inset:0'><div style='width:30px; height:20px'></div></div></div>"
                                    // Centered in a room it is wider than: held, as asked, or started.
                                    "<div class=cb><div id=c style='left:20px; right:10px; width:95px; height:10px; justify-self:center'></div></div>"
                                    "<div class=cb><div id=d style='left:20px; right:10px; width:95px; height:10px; justify-self:unsafe center'></div></div>"
                                    "<div class=cb><div id=e style='left:20px; right:10px; width:95px; height:10px; justify-self:safe center'></div></div>",
            400);
        if (layout::Fragment const* const a = at(aligned_abs, "a"); CHECK(a != nullptr)) {
            CHECK_EQ(a->width, 30.0f);
            CHECK_EQ(a->height, 20.0f);
            CHECK_EQ(a->x, 35.0f);
            CHECK_EQ(a->y, 80.0f);
        }
        if (layout::Fragment const* const b = at(aligned_abs, "b"); CHECK(b != nullptr)) {
            CHECK_EQ(b->width, 100.0f); // normal fills the room
            CHECK_EQ(b->height, 100.0f);
        }
        // The default: held inside the room and the containing block
        // together (§4.4); `unsafe` centers it as asked, `safe` starts it.
        if (layout::Fragment const* const c = at(aligned_abs, "c"); CHECK(c != nullptr))
            CHECK_EQ(c->x, 5.0f);
        if (layout::Fragment const* const d = at(aligned_abs, "d"); CHECK(d != nullptr))
            CHECK_EQ(d->x, 7.5f);
        if (layout::Fragment const* const e = at(aligned_abs, "e"); CHECK(e != nullptr))
            CHECK_EQ(e->x, 20.0f);

        // With its insets auto it is aligned in its static-position
        // rectangle: as wide as the block it would have stood in, and of no
        // height (css-position-3 §4.2).
        Page const aligned_static = lay_out("<!DOCTYPE html><body style='margin:0'>"
                                      "<div style='position:relative; width:100px; height:100px'><div style='width:80px; padding-top:10px'>"
                                      "<div id=s style='position:absolute; width:50px; height:20px; justify-self:end; align-self:center'></div>"
                                      "</div></div>",
            400);
        if (layout::Fragment const* const s = at(aligned_static, "s"); CHECK(s != nullptr)) {
            CHECK_EQ(s->x, 30.0f);
            CHECK_EQ(s->y, 0.0f);
        }

        // justify-self on a block-level box in flow (§6.1.1): fit-content
        // wide and placed in its containing block; an auto margin takes the
        // room first, and a box that does not fit starts at the start unless
        // it is `unsafe`. `auto` is the parent's justify-items.
        Page const aligned_blocks = lay_out("<!DOCTYPE html><style>.w { width: 200px } .w > div { height: 10px }</style><body style='margin:0'>"
                                    "<div class=w><div id=a style='justify-self:end'><div style='width:50px'></div></div>"
                                    "<div id=b style='width:60px; justify-self:center'></div>"
                                    "<div id=c style='width:60px; justify-self:end; margin-right:auto'></div>"
                                    "<div id=d style='width:260px; justify-self:end'></div>"
                                    "<div id=e style='width:260px; justify-self:unsafe end'></div>"
                                    "<div id=f style='justify-self:stretch'></div></div>"
                                    "<div class=w style='justify-items:center'><div id=g style='width:60px'></div>"
                                    "<span><div id=h style='width:60px'></div></span></div>",
            400);
        if (layout::Fragment const* const a = at(aligned_blocks, "a"); CHECK(a != nullptr)) {
            CHECK_EQ(a->width, 50.0f);
            CHECK_EQ(a->x, 150.0f);
        }
        if (layout::Fragment const* const b = at(aligned_blocks, "b"); CHECK(b != nullptr))
            CHECK_EQ(b->x, 70.0f);
        if (layout::Fragment const* const c = at(aligned_blocks, "c"); CHECK(c != nullptr))
            CHECK_EQ(c->x, 0.0f);
        if (layout::Fragment const* const d = at(aligned_blocks, "d"); CHECK(d != nullptr))
            CHECK_EQ(d->x, 0.0f);
        if (layout::Fragment const* const e = at(aligned_blocks, "e"); CHECK(e != nullptr))
            CHECK_EQ(e->x, -60.0f);
        if (layout::Fragment const* const f = at(aligned_blocks, "f"); CHECK(f != nullptr))
            CHECK_EQ(f->width, 200.0f);
        if (layout::Fragment const* const g = at(aligned_blocks, "g"); CHECK(g != nullptr))
            CHECK_EQ(g->x, 70.0f);
        // justify-items says nothing of a block inside an inline box.
        if (layout::Fragment const* const h = at(aligned_blocks, "h"); CHECK(h != nullptr))
            CHECK_EQ(h->x, 0.0f);

        // align-content on a block container (§5.1.1): what it holds moves
        // as one, its margins kept inside; content that does not fit starts
        // at the start unless `unsafe` says otherwise.
        Page const aligned_content = lay_out("<!DOCTYPE html><style>.c { height: 100px; margin-bottom: 20px } .c > div { height: 20px; margin-top: 10px }"
                                     " .s { height: 10px }</style><body style='margin:0'>"
                                     "<div class=c style='align-content:center'><div id=a></div></div>"
                                     "<div class=c style='align-content:end'><div id=b></div></div>"
                                     "<div class='c s' style='align-content:center'><div id=c></div></div>"
                                     "<div class='c s' style='align-content:unsafe center'><div id=d></div></div>"
                                     "<div class=c style='columns:2; align-content:end'><div id=e style='margin:0'></div><div style='margin:0'></div></div>",
            400);
        if (layout::Fragment const* const a = at(aligned_content, "a"); CHECK(a != nullptr))
            CHECK_EQ(a->y, 45.0f); // (100 - 30) / 2, below its own margin
        if (layout::Fragment const* const b = at(aligned_content, "b"); CHECK(b != nullptr))
            CHECK_EQ(b->y, 120.0f + 70.0f + 10.0f);
        if (layout::Fragment const* const c = at(aligned_content, "c"); CHECK(c != nullptr))
            CHECK_EQ(c->y, 240.0f + 10.0f);
        if (layout::Fragment const* const d = at(aligned_content, "d"); CHECK(d != nullptr))
            CHECK_EQ(d->y, 270.0f + 10.0f - 10.0f);
        if (layout::Fragment const* const e = at(aligned_content, "e"); CHECK(e != nullptr))
            CHECK_EQ(e->y, 300.0f + 80.0f); // the columns and all in them, as one

        // A flex item: `safe` gives one that does not fit its line the
        // start, and start and end are the writing mode's ends whichever
        // way the lines wrap.
        Page const aligned_flex = lay_out("<!DOCTYPE html><style>.f { display: flex; width: 30px; height: 30px; margin-bottom: 30px }"
                                    " .f > div { flex: none; width: 100% }</style><body style='margin:0'>"
                                    "<div class=f><div id=a style='height:40px; align-self:end'></div></div>"
                                    "<div class=f><div id=b style='height:40px; align-self:safe end'></div></div>"
                                    "<div class=f style='flex-wrap:wrap-reverse'><div id=c style='height:10px; align-self:start'></div></div>"
                                    "<div class=f style='flex-wrap:wrap-reverse'><div id=d style='height:10px; align-self:flex-start'></div></div>",
            400);
        if (layout::Fragment const* const a = at(aligned_flex, "a"); CHECK(a != nullptr))
            CHECK_EQ(a->y, -10.0f);
        if (layout::Fragment const* const b = at(aligned_flex, "b"); CHECK(b != nullptr))
            CHECK_EQ(b->y, 60.0f);
        if (layout::Fragment const* const c = at(aligned_flex, "c"); CHECK(c != nullptr))
            CHECK_EQ(c->y, 120.0f);
        if (layout::Fragment const* const d = at(aligned_flex, "d"); CHECK(d != nullptr))
            CHECK_EQ(d->y, 180.0f + 20.0f);

        // A block-level ::before with a width of its own is part of what
        // its box holds when that is measured.
        Page const measured_before = lay_out("<!DOCTYPE html><style>#f { float: left } #f::before { content: ''; display: block; width: 20px; height: 5px }"
                                       "</style><body style='margin:0'><div id=f></div>",
            400);
        // (The generated box is the element's too: the first is its own.)
        if (std::vector<layout::Fragment const*> const f = pieces_of(measured_before, "f"); CHECK_EQ(f.size(), 2u))
            CHECK_EQ(f[0]->width, 20.0f);

        // In a vertical box of a definite width a child's percentage block
        // size is of that width.
        Page const vertical_percent = lay_out("<!DOCTYPE html><body style='margin:0'>"
                                      "<div style='writing-mode:vertical-rl; width:100px; height:100px'>"
                                      "<div id=v style='width:75%; height:50%'></div></div>",
            400);
        if (layout::Fragment const* const v = at(vertical_percent, "v"); CHECK(v != nullptr)) {
            CHECK_EQ(v->width, 75.0f);
            CHECK_EQ(v->height, 50.0f);
        }
    }

    return test::report("layout");
}
