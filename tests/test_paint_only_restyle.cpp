// Restyles whose changes are paint's alone (M7.16 row 1): an animation's
// step that turns a box, fades it or moves an <svg> shape's stroke. The
// restyle says so and names the elements, an animation's mark computes the
// element alone, and the boxes as laid out, brought up to date in place,
// paint exactly what a fresh layout of the same styles paints. A change
// that moves a box (a width, a transform that only moves it, one that
// comes or goes) asks for layout.

#include "Test.h"

#include "core/Bitmap.h"
#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "paint/Painter.h"
#include "text/FontManager.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace sashfold;

namespace {

constexpr std::string_view sheet = R"CSS(
body { margin: 0; font-family: "Sashfold Mono"; font-size: 16px; line-height: 20px }
div { width: 60px; height: 40px; margin: 10px; background-color: rgb(200, 30, 30) }
p { margin: 0 }
p::first-line { color: rgb(0, 0, 200) }
#deco::before { content: "x" }
)CSS";

constexpr std::string_view html = R"HTML(<!doctype html><body>
<div id="fade" style="opacity: 0.5"></div>
<div id="turn" style="transform: rotate(10deg)"></div>
<div id="move" style="transform: translate(5px, 0)"></div>
<div id="wide"></div>
<p id="text">some words in a line</p>
<span id="deco">decorated</span>
<svg id="icon" width="40" height="40"><circle id="ring" cx="20" cy="20" r="15" fill="none" stroke="black"
  stroke-width="4" stroke-dasharray="40 60" style="stroke-dashoffset: 0"/></svg>
</body>)HTML";

dom::Element* by_id(dom::Node& node, std::string_view id)
{
    if (node.is_element()) {
        auto& element = static_cast<dom::Element&>(node);
        if (dom::Attr const* attribute = element.find_attribute("id"); attribute && attribute->value == id)
            return &element;
    }
    for (dom::Node* child : node.children()) {
        if (dom::Element* found = by_id(*child, id))
            return found;
    }
    return nullptr;
}

// The style attribute rewritten as an animation's step changes a value:
// no mark of an attribute, the animation's own.
void animate(dom::Element& element, std::string value)
{
    for (dom::Attr& attribute : element.attributes()) {
        if (attribute.local_name == "style") {
            attribute.value = std::move(value);
            element.mark_style_animated();
            return;
        }
    }
    element.attributes().push_back(dom::Attr { "style", std::move(value), "", "" });
    element.mark_style_animated();
}

struct Page {
    std::unique_ptr<dom::Document> document = html::parse_document(html);
    css::StyleSet set { std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } } };
    css::StyleMap styles;
    css::StyleRecord record;
    layout::ImageMap images;
    layout::LayoutResult laid_out;

    Page()
    {
        css::update_styles(*document, set, styles, record);
        laid_out = layout::layout_document(*document, styles, 400, &images, nullptr, 300);
    }
    dom::Element& operator[](std::string_view id) { return *by_id(*document, id); }
};

Bitmap painted(layout::LayoutResult const& page)
{
    Bitmap bitmap(400, 300, Color { 255, 255, 255, 255 });
    paint::paint_page(bitmap, page);
    return bitmap;
}

// The change, restyled and brought into the boxes in place: whether the
// restyle said the boxes stand, whether they took it, and whether the page
// then paints as a fresh layout of the same styles does.
struct Outcome {
    css::RestyleOutcome restyle;
    bool kept = false;
    bool same_picture = false;
};

Outcome step(Page& page)
{
    Outcome outcome;
    outcome.restyle = css::update_styles(*page.document, page.set, page.styles, page.record);
    if (outcome.restyle.layout)
        return outcome;
    outcome.kept = layout::restyle_in_place(page.laid_out, outcome.restyle.repainted, page.styles, &page.images);
    if (outcome.kept) {
        layout::LayoutResult const fresh = layout::layout_document(*page.document, page.styles, 400, &page.images, nullptr, 300);
        outcome.same_picture = painted(page.laid_out).pixels() == painted(fresh).pixels();
    }
    return outcome;
}

bool names(css::RestyleOutcome const& outcome, dom::Element const& element)
{
    return std::find(outcome.repainted.begin(), outcome.repainted.end(), &element) != outcome.repainted.end();
}

} // namespace

int main()
{
    text::FontManager::instance().set_system_fonts(false);
    {
        Page page;
        animate(page["fade"], "opacity: 0.8");
        Outcome const faded = step(page);
        CHECK(!faded.restyle.layout);
        CHECK_EQ(faded.restyle.computed, std::size_t { 1 }); // the element alone, nothing it could reach
        CHECK(names(faded.restyle, page["fade"]));
        CHECK(faded.kept && faded.same_picture);

        animate(page["turn"], "transform: rotate(35deg)");
        Outcome const turned = step(page);
        CHECK(!turned.restyle.layout);
        CHECK(turned.kept && turned.same_picture); // the box's transform, made again

        animate(page["ring"], "stroke-dashoffset: 25");
        Outcome const stroked = step(page);
        CHECK(!stroked.restyle.layout);
        CHECK(stroked.kept && stroked.same_picture); // the <svg>'s picture, drawn again

        // Computed again with nothing changed (a step that moved no value):
        // its ::before keeps the style object its box points at, or the box
        // kept would point at a freed one.
        css::GeneratedContent const* const decorated = page.styles.at(&page["deco"]).generated.get();
        CHECK(decorated != nullptr);
        page["deco"].mark_style_animated();
        Outcome const unchanged = step(page);
        CHECK(!unchanged.restyle.layout);
        CHECK_EQ(unchanged.restyle.computed, std::size_t { 1 });
        CHECK(page.styles.at(&page["deco"]).generated.get() == decorated);
        CHECK(unchanged.kept && unchanged.same_picture);

        animate(page["text"], "color: rgb(0, 120, 0)");
        CHECK(step(page).restyle.layout); // a text color reaches the lines' styles: laid out

        animate(page["move"], "transform: translate(25px, 0)");
        Outcome const moved = step(page);
        CHECK(!moved.restyle.layout);
        CHECK(!moved.kept); // a move was made by layout: laid out again

        animate(page["wide"], "width: 90px");
        CHECK(step(page).restyle.layout);

        animate(page["fade"], "opacity: 1");
        CHECK(step(page).restyle.layout); // no longer a stacking context

        animate(page["wide"], "transform: rotate(5deg)");
        CHECK(step(page).restyle.layout); // a transform that came
    }
    return test::report("paint_only_restyle");
}
