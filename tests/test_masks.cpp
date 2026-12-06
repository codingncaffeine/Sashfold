#include "Test.h"

#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"
#include "paint/Painter.h"
#include "text/FontManager.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

// CSS masks (css-masking-1 §6): the mask properties and their -webkit-
// names through the cascade, the shorthands, and what the painter shows of
// a masked box: layers laid out as background layers, read by alpha or
// luminance, joined by their operators, cut to their clip box; a picture
// that is missing hides, a reference to an SVG mask element (not drawn
// yet) hides nothing. Also the three- and four-value positions the mask
// and background properties share.

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document;
    css::StyleMap styles;
    layout::LayoutResult result;
};

Page lay_out(std::string_view body)
{
    Page page;
    page.document = html::parse_document(
        "<!doctype html><html><head><style>body { margin: 0 } div { width: 100px; height: 100px; background: rgb(255, 0, 0) }"
        "</style></head><body>"
        + std::string(body) + "</body></html>");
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

Bitmap paint_canvas(Page const& page, layout::BackgroundImages const* backgrounds = nullptr)
{
    Bitmap canvas(400, 100, page.result.canvas_background);
    paint::paint_page(canvas, page.result, 0, 0, backgrounds);
    return canvas;
}

bool near(Color a, Color b, int tolerance = 3)
{
    auto const close = [tolerance](std::uint8_t x, std::uint8_t y) {
        return (x > y ? x - y : y - x) <= tolerance;
    };
    return close(a.r, b.r) && close(a.g, b.g) && close(a.b, b.b);
}

bool same_length(css::LengthPercent const& length, css::LengthPercent::Kind kind, float value, float percent = 0)
{
    return length.kind == kind && length.value == value && length.percent == percent;
}

Color const white = Color::rgb(255, 255, 255);
Color const red = Color::rgb(255, 0, 0);

} // namespace

int main()
{
    text::FontManager::instance().set_system_fonts(false);
    using Kind = css::LengthPercent::Kind;

    // --- The values through the cascade -------------------------------------------
    {
        Page const page = lay_out(R"HTML(
<div id="none"></div>
<div id="list" style="mask-image: linear-gradient(red, blue), url(https://x.test/m.png); mask-mode: luminance, alpha;
  mask-repeat: no-repeat space; mask-position: right 10px bottom 20%; mask-size: contain, 5px auto;
  mask-origin: content-box, fill-box; mask-clip: no-clip; mask-composite: subtract, exclude"></div>
<div id="short" style="mask: url(https://x.test/m.png) center / 50% repeat-x padding-box no-clip intersect alpha, linear-gradient(red, red)"></div>
<div id="webkit" style="-webkit-mask: url(https://x.test/m.png) 1px 2px / 3px 4px; -webkit-mask-composite: source-in, xor, destination-out; -webkit-mask-clip: content"></div>
<div id="ref" style="mask-image: url(#m)"></div>
<div id="off" style="mask-image: url(https://x.test/m.png); mask: none"></div>
<div id="bad" style="mask-image: url(https://x.test/m.png); mask-composite: source-over; mask-mode: auto; -webkit-mask-mode: alpha;
  mask-clip: no-clip no-clip; mask-size: -1px; mask-repeat: repeat-x repeat-y; mask: red"></div>
<div id="bg" style="background-position: right 30px top; background-image: linear-gradient(red, red)"></div>
<div id="bg2" style="background-position: center bottom 25%; background-image: linear-gradient(red, red)"></div>
<div id="bg3" style="background-position: bottom 10px right 5%; background-image: linear-gradient(red, red)"></div>
<div id="bg4" style="background-position: left 10px top 10px 5px; background-image: linear-gradient(red, red)"></div>
)HTML");
        css::ComputedStyle const* const none = style_of(page, "none");
        if (CHECK(none))
            CHECK(!none->masked() && !none->paints_through_effects() && !none->effects_stack());

        css::ComputedStyle const* const list = style_of(page, "list");
        if (CHECK(list && list->mask)) {
            css::Masks const& m = *list->mask;
            CHECK(list->masked() && list->paints_through_effects() && list->effects_stack());
            CHECK_EQ(m.images.size(), std::size_t { 2 });
            CHECK(m.images[0].gradient && m.images[1].url == "https://x.test/m.png");
            CHECK(m.modes.size() == 2 && m.modes[0] == css::MaskMode::Luminance && m.modes[1] == css::MaskMode::Alpha);
            CHECK(m.repeats.size() == 1 && m.repeats[0].x == css::BackgroundRepeat::NoRepeat
                && m.repeats[0].y == css::BackgroundRepeat::Space);
            if (CHECK(m.positions.size() == 1)) {
                CHECK(same_length(m.positions[0].x, Kind::Calc, -10, 100));
                CHECK(same_length(m.positions[0].y, Kind::Percent, 80));
            }
            CHECK(m.sizes.size() == 2 && m.sizes[0].kind == css::BackgroundSize::Kind::Contain
                && m.sizes[1].kind == css::BackgroundSize::Kind::Lengths && m.sizes[1].height.is_auto());
            CHECK(m.origins.size() == 2 && m.origins[0] == css::MaskBox::ContentBox && m.origins[1] == css::MaskBox::FillBox);
            CHECK(m.clips.size() == 1 && m.clips[0] == css::MaskBox::NoClip);
            CHECK(m.composites.size() == 2 && m.composites[0] == css::MaskComposite::Subtract
                && m.composites[1] == css::MaskComposite::Exclude);
        }

        // The shorthand: every part of a layer in any order, one box for the
        // origin with no-clip as the clip, and the parts not written reset.
        css::ComputedStyle const* const shorthand = style_of(page, "short");
        if (CHECK(shorthand && shorthand->mask)) {
            css::Masks const& m = *shorthand->mask;
            CHECK_EQ(m.images.size(), std::size_t { 2 });
            CHECK(m.images[0].url == "https://x.test/m.png" && m.images[1].gradient);
            CHECK(m.repeats[0].x == css::BackgroundRepeat::Repeat && m.repeats[0].y == css::BackgroundRepeat::NoRepeat);
            CHECK(same_length(m.positions[0].x, Kind::Percent, 50) && same_length(m.positions[0].y, Kind::Percent, 50));
            CHECK(m.sizes[0].kind == css::BackgroundSize::Kind::Lengths && same_length(m.sizes[0].width, Kind::Percent, 50));
            CHECK(m.origins[0] == css::MaskBox::PaddingBox && m.clips[0] == css::MaskBox::NoClip);
            CHECK(m.composites[0] == css::MaskComposite::Intersect && m.modes[0] == css::MaskMode::Alpha);
            CHECK(m.origins[1] == css::MaskBox::BorderBox && m.clips[1] == css::MaskBox::BorderBox
                && m.composites[1] == css::MaskComposite::Add && m.modes[1] == css::MaskMode::MatchSource);
        }

        // The -webkit- names: the Porter-Duff operators, the old box words.
        css::ComputedStyle const* const webkit = style_of(page, "webkit");
        if (CHECK(webkit && webkit->mask)) {
            css::Masks const& m = *webkit->mask;
            CHECK(m.sizes[0].kind == css::BackgroundSize::Kind::Lengths && same_length(m.sizes[0].width, Kind::Px, 3)
                && same_length(m.sizes[0].height, Kind::Px, 4));
            CHECK(same_length(m.positions[0].x, Kind::Px, 1) && same_length(m.positions[0].y, Kind::Px, 2));
            CHECK(m.composites.size() == 3 && m.composites[0] == css::MaskComposite::Intersect
                && m.composites[1] == css::MaskComposite::Exclude && m.composites[2] == css::MaskComposite::DestinationOut);
            CHECK(m.clips.size() == 1 && m.clips[0] == css::MaskBox::ContentBox);
        }

        // A reference to an SVG mask element keeps its fragment, unresolved.
        css::ComputedStyle const* const reference = style_of(page, "ref");
        if (CHECK(reference && reference->mask))
            CHECK_EQ(reference->mask->images[0].url, std::string("#m"));

        css::ComputedStyle const* const off = style_of(page, "off");
        if (CHECK(off))
            CHECK(!off->masked());

        // Values outside each grammar leave the property as it was.
        css::ComputedStyle const* const bad = style_of(page, "bad");
        if (CHECK(bad && bad->mask)) {
            css::Masks const& m = *bad->mask;
            CHECK(m.images[0].url == "https://x.test/m.png");
            CHECK(m.composites.size() == 1 && m.composites[0] == css::MaskComposite::Add);
            CHECK(m.modes.size() == 1 && m.modes[0] == css::MaskMode::MatchSource);
            CHECK(m.clips.size() == 1 && m.clips[0] == css::MaskBox::BorderBox);
            CHECK(m.sizes.size() == 1 && m.sizes[0].kind == css::BackgroundSize::Kind::Auto);
            CHECK(m.repeats.size() == 1 && m.repeats[0].x == css::BackgroundRepeat::Repeat);
        }

        // The three- and four-value positions, on a background too.
        auto const position = [&](std::string_view id) -> css::BackgroundPosition const* {
            css::ComputedStyle const* const style = style_of(page, id);
            return style && style->background_positions && !style->background_positions->empty()
                ? &style->background_positions->front()
                : nullptr;
        };
        if (css::BackgroundPosition const* p = position("bg"); CHECK(p))
            CHECK(same_length(p->x, Kind::Calc, -30, 100) && same_length(p->y, Kind::Percent, 0));
        if (css::BackgroundPosition const* p = position("bg2"); CHECK(p))
            CHECK(same_length(p->x, Kind::Percent, 50) && same_length(p->y, Kind::Percent, 75));
        if (css::BackgroundPosition const* p = position("bg3"); CHECK(p))
            CHECK(same_length(p->x, Kind::Percent, 95) && same_length(p->y, Kind::Calc, -10, 100));
        css::ComputedStyle const* const bg4 = style_of(page, "bg4");
        if (CHECK(bg4))
            CHECK(!bg4->background_positions || bg4->background_positions->front().x.value == 0);
    }

    // --- What shows --------------------------------------------------------------
    // A gradient's alpha: the top half shows, the bottom half is gone.
    {
        Page const page = lay_out(R"HTML(<div style="mask-image: linear-gradient(black 50%, transparent 50%)"></div>)HTML");
        Bitmap const canvas = paint_canvas(page);
        CHECK(near(canvas.pixel(50, 20), red));
        CHECK(near(canvas.pixel(50, 80), white));
    }
    // -webkit-mask-image, and a mask fading the box across.
    {
        Page const page = lay_out(R"HTML(<div style="-webkit-mask-image: linear-gradient(to right, black, transparent)"></div>)HTML");
        Bitmap const canvas = paint_canvas(page);
        CHECK(near(canvas.pixel(2, 50), red, 12));
        CHECK(near(canvas.pixel(50, 50), Color::rgb(255, 128, 128), 12));
        CHECK(near(canvas.pixel(97, 50), white, 12));
    }
    // The operators, each over two halves: the left half (the top layer)
    // and the top half (the layer below it).
    {
        Page const page = lay_out(
            R"HTML(<div style="display: flex; width: 400px; background: none">
<div style="mask-image: linear-gradient(to right, black 50%, transparent 50%), linear-gradient(black 50%, transparent 50%); mask-composite: add"></div>
<div style="mask-image: linear-gradient(to right, black 50%, transparent 50%), linear-gradient(black 50%, transparent 50%); mask-composite: subtract"></div>
<div style="mask-image: linear-gradient(to right, black 50%, transparent 50%), linear-gradient(black 50%, transparent 50%); mask-composite: intersect"></div>
<div style="mask-image: linear-gradient(to right, black 50%, transparent 50%), linear-gradient(black 50%, transparent 50%); mask-composite: exclude"></div>
</div>)HTML");
        Bitmap const canvas = paint_canvas(page);
        // The quarters, top left, top right, bottom left, bottom right.
        auto const quarters = [&](int box) {
            int const x = box * 100;
            std::string out;
            for (auto const& [dx, dy] : { std::pair { 25, 25 }, { 75, 25 }, { 25, 75 }, { 75, 75 } })
                out += near(canvas.pixel(x + dx, dy), red) ? 'R' : near(canvas.pixel(x + dx, dy), white) ? '.' : '?';
            return out;
        };
        CHECK_EQ(quarters(0), std::string("RRR."));
        CHECK_EQ(quarters(1), std::string("..R."));
        CHECK_EQ(quarters(2), std::string("R..."));
        CHECK_EQ(quarters(3), std::string(".RR."));
    }
    // Luminance: white shows, black hides.
    {
        Page const page = lay_out(R"HTML(<div style="mask-image: linear-gradient(white 50%, black 50%); mask-mode: luminance"></div>)HTML");
        Bitmap const canvas = paint_canvas(page);
        CHECK(near(canvas.pixel(50, 20), red));
        CHECK(near(canvas.pixel(50, 80), white));
    }
    // The clip box: content-box keeps the padding out; no-clip lets a tile
    // reach past the border box's edge into the ink that overflows it.
    {
        Page const page = lay_out(R"HTML(<div style="padding: 20px; width: 60px; height: 60px; box-sizing: border-box;
  mask-image: linear-gradient(black, black); mask-clip: content-box"></div>)HTML");
        Bitmap const canvas = paint_canvas(page);
        CHECK(near(canvas.pixel(10, 50), white));
        CHECK(near(canvas.pixel(30, 30), red));
    }
    // Size and position: a 20px no-repeat tile at the bottom right.
    {
        Page const page = lay_out(R"HTML(<div style="mask: linear-gradient(black, black) right bottom / 20px 20px no-repeat"></div>)HTML");
        Bitmap const canvas = paint_canvas(page);
        CHECK(near(canvas.pixel(90, 90), red));
        CHECK(near(canvas.pixel(70, 90), white));
        CHECK(near(canvas.pixel(90, 70), white));
    }
    // A picture: drawn as its alpha; one that did not load hides the box; a
    // reference to an SVG mask element hides nothing.
    {
        Page const page = lay_out(R"HTML(<div style="mask: url(https://x.test/half.png) 0 0 / 100% 100%"></div>
<div style="mask-image: url(https://x.test/missing.png)"></div>
<div style="mask-image: url(#m)"></div>)HTML");
        auto half = std::make_shared<Bitmap>(2, 2, Color::rgba(0, 0, 0, 0));
        half->set_pixel(0, 0, Color::rgba(0, 0, 0, 255));
        half->set_pixel(1, 0, Color::rgba(0, 0, 0, 255));
        layout::BackgroundImages backgrounds;
        backgrounds.emplace("https://x.test/half.png", half);
        backgrounds.emplace("https://x.test/missing.png", nullptr);
        Bitmap const canvas = paint_canvas(page, &backgrounds);
        CHECK(near(canvas.pixel(50, 10), red));
        CHECK(near(canvas.pixel(50, 90), white));
        Bitmap tall(400, 300, page.result.canvas_background);
        paint::paint_page(tall, page.result, 0, 0, &backgrounds);
        CHECK(near(tall.pixel(50, 150), white));
        CHECK(near(tall.pixel(50, 250), red));
    }
    // Opacity and a mask together: both apply.
    {
        Page const page = lay_out(R"HTML(<div style="opacity: 0.5; mask-image: linear-gradient(black 50%, transparent 50%)"></div>)HTML");
        Bitmap const canvas = paint_canvas(page);
        CHECK(near(canvas.pixel(50, 20), Color::rgb(255, 128, 128), 4));
        CHECK(near(canvas.pixel(50, 80), white));
    }

    // A mask on a generated box, the way sites draw icons: an empty
    // inline-block ::before (a box of its own on the line, sized as its
    // style says, the text after it) and a block ::after.
    {
        Page const page = lay_out(R"HTML(<p id="p" style="margin: 0; font-size: 10px">text</p>
<style>
#p::before { content: ''; display: inline-block; width: 40px; height: 20px; background: rgb(255, 0, 0);
  mask-image: linear-gradient(to right, black 50%, transparent 50%) }
#p::after { content: ''; display: block; width: 40px; height: 20px; background: rgb(255, 0, 0);
  mask-image: linear-gradient(to right, black 50%, transparent 50%) }
</style>)HTML");
        Bitmap const canvas = paint_canvas(page);
        // The ::before box is sized as written, not by its (empty) text.
        bool sized = false;
        std::function<void(layout::Fragment const&)> find = [&](layout::Fragment const& fragment) {
            for (layout::Fragment const& child : fragment.children) {
                sized = sized || (child.width == 40 && child.height == 20 && child.y < 20);
                find(child);
            }
        };
        find(page.result.root);
        CHECK(sized);
        // Down the left half of the boxes: two red bands, the ::before on the
        // line and the ::after below it; down the right half, none.
        int bands = 0;
        bool in_band = false;
        bool right_clear = true;
        for (int y = 0; y < 100; ++y) {
            bool const left = near(canvas.pixel(10, y), red);
            bands += left && !in_band ? 1 : 0;
            in_band = left;
            right_clear = right_clear && !near(canvas.pixel(30, y), red);
        }
        CHECK_EQ(bands, 2);
        CHECK(right_clear);
    }

    return sashfold::test::report("masks");
}
