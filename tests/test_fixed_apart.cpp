// The page's fixed boxes painted apart from the rest (paint::FixedBoxes),
// for the window to scroll the page under them on its own: the page without
// them, with them drawn over it, is the page painted whole, pixel for
// pixel. A positioned box that paints over a fixed one in the same column
// tangles the two (they are then painted together); one beside it, or one
// clipped to nothing as a screen reader's label is, does not.

#include "Test.h"

#include "core/Bitmap.h"
#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "paint/Painter.h"
#include "text/FontManager.h"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace sashfold;

namespace {

layout::LayoutResult lay_out(std::string_view html, std::string_view sheet)
{
    static std::vector<std::unique_ptr<dom::Document>> kept;
    static std::vector<std::unique_ptr<css::StyleMap>> styles;
    kept.push_back(html::parse_document(html));
    css::StyleSet const set { std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } } };
    css::StyleRecord record;
    styles.push_back(std::make_unique<css::StyleMap>());
    css::update_styles(*kept.back(), set, *styles.back(), record);
    return layout::layout_document(*kept.back(), *styles.back(), 400, nullptr, nullptr, 300);
}

constexpr std::string_view sheet = R"CSS(
body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
.head { position: fixed; top: 0; left: 0; right: 0; height: 40px; background: rgba(20, 40, 160, 0.8); z-index: 5 }
.side { position: fixed; top: 60px; left: 0; width: 80px; height: 120px; background: rgb(160, 30, 30) }
.post { margin: 10px 0 0 100px; height: 150px; background: rgb(30, 150, 60) }
.raised { position: relative; z-index: 1; margin-left: 100px; height: 50px; background: rgb(240, 200, 0) }
.over { position: relative; z-index: 9; height: 30px; background: rgb(0, 0, 0) }
.hidden { position: absolute; width: 1px; height: 1px; overflow: hidden; clip: rect(0 0 0 0); white-space: nowrap }
)CSS";

} // namespace

int main()
{
    text::FontManager::instance().set_system_fonts(false);
    {
        // A header over everything and a sidebar under the posts' column.
        layout::LayoutResult const page = lay_out(
            R"HTML(<!doctype html><body><div class="head"></div><div class="side"></div>
<div class="post">one</div><div class="raised">raised</div><span class="hidden">for screen readers only, a long label</span>
<div class="post">two</div></body>)HTML",
            sheet);
        CHECK(paint::fixed_apart(page) == paint::FixedApart::Apart);
        for (float scrolled : { 0.0f, -40.0f }) {
            Bitmap whole(400, 300);
            paint::paint_page(whole, page, 0, scrolled);
            Bitmap apart(400, 300);
            paint::paint_page(apart, page, 0, scrolled, nullptr, nullptr, nullptr, nullptr, paint::FixedBoxes::Without);
            Bitmap fixed(400, 300, Color::rgba(0, 0, 0, 0));
            paint::paint_page(fixed, page, 0, scrolled, nullptr, nullptr, nullptr, nullptr, paint::FixedBoxes::Only);
            apart.draw(fixed, 0, 0);
            CHECK(apart.pixels() == whole.pixels()); // the two parts make the whole
            Bitmap under(400, 300);
            paint::paint_page(under, page, 0, scrolled, nullptr, nullptr, nullptr, nullptr, paint::FixedBoxes::Without);
            CHECK(under.pixels() != whole.pixels()); // and the fixed boxes were left out of the page
        }
    }
    {
        // A box that paints over the header, across its column.
        layout::LayoutResult const page
            = lay_out(R"HTML(<!doctype html><body><div class="head"></div><div class="over"></div></body>)HTML", sheet);
        CHECK(paint::fixed_apart(page) == paint::FixedApart::Tangled);
    }
    {
        layout::LayoutResult const page
            = lay_out(R"HTML(<!doctype html><body><div class="post">no fixed box</div></body>)HTML", sheet);
        CHECK(paint::fixed_apart(page) == paint::FixedApart::None);
    }
    return test::report("fixed_apart");
}
