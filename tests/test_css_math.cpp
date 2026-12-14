#include "Test.h"

#include "core/Bitmap.h"
#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "paint/Painter.h"
#include "text/FontManager.h"

#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// The math functions of css-values-4 in a style and on the page: min(),
// clamp() and round() between percentages and lengths, which layout works
// out; numbers from calc() for any property that takes one; calc() and the
// relative form in colors; and what is painted by the properties that read
// them — blend modes, a background cut to text, gradients, border images,
// and balanced lines.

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
    page.styles = css::resolve_styles(*page.document, css::collect_stylesheets(*page.document, nullptr, {}), {}, nullptr);
    page.result = layout::layout_document(*page.document, page.styles, 400);
    return page;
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

css::ComputedStyle const* style_of(Page const& page, std::string_view id)
{
    dom::Element const* element = find_element(*page.document, id);
    if (!element)
        return nullptr;
    auto const it = page.styles.find(element);
    return it == page.styles.end() ? nullptr : &it->second;
}

layout::Fragment const* box_of(layout::Fragment const& box, dom::Element const* element)
{
    if (box.element == element)
        return &box;
    for (layout::Fragment const& child : box.children) {
        if (layout::Fragment const* found = box_of(child, element))
            return found;
    }
    return nullptr;
}

layout::Fragment const* box_of(Page const& page, std::string_view id) { return box_of(page.result.root, find_element(*page.document, id)); }

// Width of `#a` in a 400 px page with no margins, given this much style.
float width_with(std::string const& style)
{
    Page const page = lay_out("<!doctype html><body style='margin:0'><div id=a style='" + style + "'>");
    layout::Fragment const* box = box_of(page, "a");
    return box ? box->width : -1;
}

Color color_with(std::string const& color)
{
    Page const page = lay_out("<!doctype html><p id=a style='color:" + color + "'>");
    return style_of(page, "a")->color;
}

Bitmap painted(Page const& page, int width, int height)
{
    Bitmap target(width, height);
    paint::paint_page(target, page.result);
    return target;
}

bool near(Color a, Color b, int by = 2)
{
    return std::abs(a.r - b.r) <= by && std::abs(a.g - b.g) <= by && std::abs(a.b - b.b) <= by;
}

void test_lengths()
{
    CHECK_EQ(width_with("width:min(100%,300px)"), 300.0f);
    CHECK_EQ(width_with("width:min(50%,300px)"), 200.0f);
    CHECK_EQ(width_with("width:min(100% - 2rem,1200px)"), 368.0f);
    CHECK_EQ(width_with("max-width:max(25%,150px)"), 150.0f);
    CHECK_EQ(width_with("width:clamp(10px,50%,120px)"), 120.0f);
    CHECK_EQ(width_with("width:clamp(250px,50%,none)"), 250.0f);
    CHECK_EQ(width_with("width:calc(min(100%,300px) / 2 + 10px)"), 160.0f);
    CHECK_EQ(width_with("width:round(up,30%,50px)"), 150.0f);
    CHECK_EQ(width_with("width:calc(1px * pow(2,5))"), 32.0f);
    CHECK_EQ(width_with("width:calc(100px * sin(30deg))"), 50.0f);
    CHECK_EQ(width_with("line-height:20px;width:3lh"), 60.0f);
    // The lower end of a clamp() wins over an upper one below it.
    CHECK_EQ(width_with("width:clamp(200px,10px,100px)"), 200.0f);
    // A number is no length, though it is 0: the width stays auto.
    CHECK_EQ(width_with("width:calc(0)"), 400.0f);
    CHECK_EQ(width_with("width:min(100%,3)"), 400.0f);
}

void test_numbers()
{
    Page const page = lay_out("<!doctype html><div id=a style='opacity:calc(1 - .75);z-index:calc(1 + 2);line-height:calc(3/2);flex-grow:min(2,5)'>");
    css::ComputedStyle const* style = style_of(page, "a");
    CHECK_EQ(style->opacity, 0.25f);
    CHECK_EQ(style->flex_grow, 2.0f);
    CHECK(style->line_height.kind == css::LineHeight::Kind::Number && style->line_height.value == 1.5f);
}

void test_colors()
{
    CHECK(color_with("rgb(calc(1 + 2) 4 5)") == Color::rgb(3, 4, 5));
    CHECK(color_with("hsl(calc(60 + 60) calc(50% + 50%) 50%)") == Color::rgb(0, 255, 0));
    CHECK(color_with("rgb(from rgb(10 20 30) b g r)") == Color::rgb(30, 20, 10));
    CHECK(color_with("rgb(from lime r g b / 50%)") == Color::rgba(0, 255, 0, 128));
    CHECK(color_with("hsl(from red calc(h + 240) s l)") == Color::rgb(0, 0, 255));
    CHECK(near(color_with("oklch(from #336699 l c h)"), Color::rgb(0x33, 0x66, 0x99)));
    // A keyword of another function's channels is no color.
    CHECK(color_with("rgb(from red h g b)") == Color::rgb(0, 0, 0));
}

void test_painting()
{
    {
        Page const page = lay_out("<!doctype html><body style='margin:0;background:#ff0'><div style='width:20px;height:20px;background:#0ff;mix-blend-mode:multiply'></div>"
                                  "<div style='isolation:isolate'><div style='width:20px;height:20px;background:#0ff;mix-blend-mode:multiply'></div></div>"
                                  "<div style='width:20px;height:20px;background:linear-gradient(#0ff,#0ff),#ff0;background-blend-mode:multiply'></div>");
        Bitmap const shown = painted(page, 40, 80);
        CHECK(near(shown.pixel(5, 5), Color::rgb(0, 255, 0)));
        CHECK(near(shown.pixel(5, 25), Color::rgb(0, 255, 255))); // nothing in its own group to blend with
        CHECK(near(shown.pixel(5, 45), Color::rgb(0, 255, 0)));
    }
    {
        // The text's ink takes the background, and the rest of the box none.
        Page const page = lay_out("<!doctype html><body style='margin:0'><div style='font-size:40px;line-height:50px;color:transparent;background:red;background-clip:text'>MMM</div>");
        Bitmap const shown = painted(page, 400, 50);
        int red = 0;
        int other = 0;
        for (int y = 0; y < 50; ++y) {
            for (int x = 0; x < 400; ++x) {
                Color const c = shown.pixel(x, y);
                red += c == Color::rgb(255, 0, 0);
                other += c == Color::rgb(255, 255, 255);
            }
        }
        CHECK(red > 100);
        CHECK(other > 10000);
    }
    {
        Page const page = lay_out("<!doctype html><body style='margin:0'><div style='width:40px;height:40px;background:conic-gradient(red 25%,lime 0 50%,blue 0 75%,black 0)'></div>"
                                  "<div style='width:40px;height:40px;background:radial-gradient(circle 10px,red 99%,blue)'></div>");
        Bitmap const shown = painted(page, 40, 80);
        CHECK(shown.pixel(30, 10) == Color::rgb(255, 0, 0));
        CHECK(shown.pixel(30, 30) == Color::rgb(0, 255, 0));
        CHECK(shown.pixel(10, 30) == Color::rgb(0, 0, 255));
        CHECK(shown.pixel(10, 10) == Color::rgb(0, 0, 0));
        CHECK(shown.pixel(20, 60) == Color::rgb(255, 0, 0));
        CHECK(shown.pixel(20, 74) == Color::rgb(0, 0, 255));
    }
    {
        Page const page = lay_out("<!doctype html><body style='margin:0'><div style='width:20px;height:20px;border:10px solid red;border-image:linear-gradient(blue,blue) 1'></div>");
        Bitmap const shown = painted(page, 40, 40);
        CHECK(shown.pixel(5, 20) == Color::rgb(0, 0, 255));
        CHECK(shown.pixel(20, 20) == Color::rgb(255, 255, 255));
    }
}

void test_wrapping()
{
    std::string const words = "aaaa bbbb cccc dddd eeee";
    auto const lines = [&](std::string const& style) {
        Page const page = lay_out("<!doctype html><body style='margin:0'><div id=a style='width:200px;font:16px monospace;" + style + "'>" + words + "</div>");
        return box_of(page, "a")->lines;
    };
    std::size_t const plain = lines("").size();
    CHECK(plain >= 2);
    CHECK_EQ(lines("text-wrap:nowrap").size(), 1u);
    CHECK_EQ(lines("white-space:nowrap;text-wrap:wrap").size(), plain);
    CHECK_EQ(lines("text-wrap:balance").size(), plain); // as few lines as ever
}

}

int main()
{
    text::FontManager::instance().set_system_fonts(false);
    test_lengths();
    test_numbers();
    test_colors();
    test_painting();
    test_wrapping();
    return sashfold::test::report("css math");
}
