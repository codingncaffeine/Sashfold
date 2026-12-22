#include "Test.h"

#include "css/ContainerQueries.h"
#include "css/Parser.h"
#include "css/StyleResolver.h"
#include "css/Stylesheets.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"

#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Container queries (css-conditional-5): the @container prelude read into
// a tree, its three-valued answers, and the whole loop — styles, layout,
// the containers measured, styles again — on real pages, whole and
// incremental.

using namespace sashfold;

namespace {

std::optional<std::vector<css::ContainerCondition>> prelude(std::string_view text)
{
    return css::parse_container_prelude(css::parse_component_value_list(text));
}

bool valid(std::string_view text)
{
    return prelude(text).has_value();
}

css::QueryTruth answer(std::string_view text, float width, float height, bool inline_only = false)
{
    std::optional<std::vector<css::ContainerCondition>> const conditions = prelude(text);
    if (!conditions || conditions->size() != 1 || !conditions->front().query)
        return css::QueryTruth::Unknown;
    css::ContainerProbe probe;
    probe.size = css::ContainerSize { width, height };
    probe.inline_only = inline_only;
    probe.length = [](std::vector<css::ComponentValue> const& values) -> std::optional<double> {
        for (css::ComponentValue const& value : values) {
            if (value.is_token(css::Token::Type::Dimension) && value.token().unit == "px")
                return value.token().numeric_value;
        }
        return std::nullopt;
    };
    return css::evaluate(*conditions->front().query, probe);
}

struct Page {
    std::unique_ptr<dom::Document> document;
    std::optional<css::StyleSet> set;
    css::StyleMap styles;
    css::StyleRecord record;
    layout::LayoutResult result;

    void lay_out()
    {
        result = layout::layout_document(*document, styles, 800, nullptr, nullptr, 600);
    }
    // Brought up to date as the window does it: incrementally.
    void refresh()
    {
        css::update_styles(*document, *set, styles, record);
        lay_out();
        layout::settle_containers(*set, result, [&] {
            css::update_styles(*document, *set, styles, record);
            lay_out();
        });
    }
};

std::unique_ptr<Page> open(std::string_view html)
{
    auto page = std::make_unique<Page>();
    page->document = html::parse_document(html);
    css::MediaContext media;
    media.width = 800; // the width the page is laid out at
    media.height = 600;
    page->set.emplace(css::collect_stylesheets(*page->document, nullptr, {}, media), media);
    page->refresh();
    return page;
}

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

css::ComputedStyle const* style_of(Page const& page, std::string_view id)
{
    dom::Element const* const element = by_id(*page.document, id);
    if (!element)
        return nullptr;
    auto const found = page.styles.find(element);
    return found == page.styles.end() ? nullptr : &found->second;
}

bool near(float a, float b)
{
    return std::fabs(a - b) < 0.01f;
}

} // namespace

int main()
{
    // The grammar: a name, a query, both; lists; ranges both ways round.
    CHECK(valid("(width > 300px)"));
    CHECK(valid("card (min-width: 20em)"));
    CHECK(valid("card (width > 1px), (height < 2px)"));
    CHECK(valid("(100px < width <= 200px)"));
    CHECK(valid("not (orientation: portrait)"));
    CHECK(valid("((width) and (height)) or (aspect-ratio > 1/2)"));
    CHECK(valid("style(--theme: dark)"));
    CHECK(valid("(unknown-feature: 1)")); // <general-enclosed>: valid, unknown
    CHECK(!valid(""));
    CHECK(!valid("card")); // a name alone asks nothing
    CHECK(!valid("none (width)"));
    CHECK(!valid("and (width)"));
    CHECK(!valid("(width) and (height) or (width)")); // mixed without parentheses
    CHECK(!valid("(width),"));
    CHECK(!valid("screen and (width: 1px)"));
    if (std::optional<std::vector<css::ContainerCondition>> const named = prelude("card (width > 1px)"); CHECK(named)) {
        CHECK(named->front().name == "card");
        CHECK(named->front().needs_size);
    }
    if (std::optional<std::vector<css::ContainerCondition>> const styled = prelude("style(--a: 1)"); CHECK(styled))
        CHECK(!styled->front().needs_size);

    // Three-valued answers.
    using T = css::QueryTruth;
    CHECK(answer("(width > 300px)", 400, 100) == T::True);
    CHECK(answer("(width > 300px)", 200, 100) == T::False);
    CHECK(answer("(300px < width < 500px)", 400, 100) == T::True);
    CHECK(answer("(300px < width < 500px)", 600, 100) == T::False);
    CHECK(answer("(min-width: 400px)", 400, 100) == T::True);
    CHECK(answer("(max-height: 50px)", 400, 100) == T::False);
    CHECK(answer("(orientation: landscape)", 400, 100) == T::True);
    CHECK(answer("(aspect-ratio > 3/1)", 400, 100) == T::True);
    CHECK(answer("(unknown-feature: 1)", 400, 100) == T::Unknown);
    CHECK(answer("not (unknown-feature: 1)", 400, 100) == T::Unknown);
    CHECK(answer("(width > 1px) or (unknown-feature: 1)", 400, 100) == T::True);
    CHECK(answer("(width > 1px) and (unknown-feature: 1)", 400, 100) == T::Unknown);
    // An inline-size container has no block size to give.
    CHECK(answer("(width > 1px)", 400, 100, true) == T::True);
    CHECK(answer("(height > 1px)", 400, 100, true) == T::Unknown);
    CHECK(answer("(orientation: landscape)", 400, 100, true) == T::Unknown);

    // A size query on a page: the rule waits for the container's box.
    {
        auto const page = open(R"(<!doctype html><style>
            body { margin: 0 }
            #box { container-type: inline-size; width: 300px }
            #wide, #narrow, #units { height: 10px }
            @container (width > 200px) { #wide { width: 50px } }
            @container (width > 400px) { #narrow { width: 50px } }
            #units { width: 50cqw; padding-left: 10cqi }
            #outside { width: 10cqw }
            </style><div id=box><div id=wide></div><div id=narrow></div><div id=units></div></div><div id=outside></div>)");
        css::ComputedStyle const* const wide = style_of(*page, "wide");
        css::ComputedStyle const* const narrow = style_of(*page, "narrow");
        css::ComputedStyle const* const units = style_of(*page, "units");
        css::ComputedStyle const* const outside = style_of(*page, "outside");
        if (CHECK(wide && narrow && units && outside)) {
            CHECK(wide->width.kind == css::LengthPercent::Kind::Px && near(wide->width.value, 50));
            CHECK(narrow->width.is_auto());
            CHECK(near(units->width.value, 150)); // half of 300
            CHECK(near(units->padding_left.value, 30));
            CHECK(near(outside->width.value, 80)); // no container: the viewport's
        }
        CHECK(page->set->reads_containers());

        // The container resized: the update restyles what is inside it.
        dom::Element* const box = by_id(*page->document, "box");
        if (CHECK(box)) {
            box->attributes().push_back(dom::Attr { "style", "width: 500px", "", "" });
            box->mark_style_self();
            page->refresh();
            css::ComputedStyle const* const narrow_after = style_of(*page, "narrow");
            css::ComputedStyle const* const units_after = style_of(*page, "units");
            if (CHECK(narrow_after && units_after)) {
                CHECK(near(narrow_after->width.value, 50));
                CHECK(near(units_after->width.value, 250));
            }
        }
    }

    // Names choose among ancestors; an inline-size container cannot answer
    // a height and is passed by for one that can, and a style query asks
    // any element's custom properties.
    {
        auto const page = open(R"(<!doctype html><style>
            #outer { container: outer / size; width: 600px; height: 100px; --theme: dark }
            #inner { container-type: inline-size; width: 200px }
            @container outer (width > 500px) { #named { color: rgb(0, 128, 0) } }
            @container (height > 1px) { #tall { color: rgb(0, 128, 0) } }
            @container style(--theme: dark) { #styled { color: rgb(0, 128, 0) } }
            @container style(--theme: light) { #unstyled { color: rgb(0, 128, 0) } }
            </style><div id=outer><div id=inner><p id=named></p><p id=tall></p><p id=styled></p><p id=unstyled></p></div></div>)");
        Color const green = Color::rgb(0, 128, 0);
        css::ComputedStyle const* const named = style_of(*page, "named");
        css::ComputedStyle const* const tall = style_of(*page, "tall");
        css::ComputedStyle const* const styled = style_of(*page, "styled");
        css::ComputedStyle const* const unstyled = style_of(*page, "unstyled");
        if (CHECK(named && tall && styled && unstyled)) {
            CHECK(named->color == green);
            CHECK(tall->color == green); // #inner has no height to give: #outer is chosen, 100px tall
            CHECK(styled->color == green);
            CHECK(!(unstyled->color == green));
        }
        css::ComputedStyle const* const outer = style_of(*page, "outer");
        if (CHECK(outer)) {
            CHECK(outer->container_type == css::ComputedStyle::container_size);
            CHECK(outer->container_names == std::vector<std::string> { "outer" });
            // A size container is under size and style containment, not
            // layout containment.
            CHECK((outer->used_contain() & css::ComputedStyle::contain_size) != 0);
            CHECK((outer->used_contain() & css::ComputedStyle::contain_layout) == 0);
            CHECK(outer->contain == 0);
        }
    }

    // Size containment (css-contain-2 §3.2): the box is sized as if it
    // held nothing, or as contain-intrinsic-size says; what it holds
    // overflows.
    {
        auto const page = open(R"html(<!doctype html><style>
            body { margin: 0 }
            .tall { height: 100px; width: 300px }
            #sized { contain: size; width: 200px }
            #shrunk { float: left; container-type: inline-size; padding: 5px }
            #stated { float: left; contain: size; contain-intrinsic-size: 50px 30px }
            #inline-only { container-type: inline-size; width: 200px }
            #skipped { content-visibility: hidden; contain-intrinsic-size: 40px 25px; float: left }
            </style><div id=skipped><div id=inside class=tall></div></div><div id=sized><div class=tall></div></div><div id=shrunk><div class=tall></div></div>
            <div id=stated><div class=tall></div></div><div id=inline-only style="clear: both"><div class=tall></div></div>)html");
        auto const box = [&](std::string_view id) -> layout::Fragment const* {
            dom::Element const* const element = by_id(*page->document, id);
            std::vector<layout::Fragment const*> pending { &page->result.root };
            while (!pending.empty()) {
                layout::Fragment const* fragment = pending.back();
                pending.pop_back();
                if (fragment->element == element)
                    return fragment;
                for (layout::Fragment const& child : fragment->children)
                    pending.push_back(&child);
            }
            return nullptr;
        };
        layout::Fragment const* const sized = box("sized");
        layout::Fragment const* const shrunk = box("shrunk");
        layout::Fragment const* const stated = box("stated");
        layout::Fragment const* const inline_only = box("inline-only");
        if (CHECK(sized && shrunk && stated && inline_only)) {
            CHECK(near(sized->height, 0)); // its content does not hold it open
            CHECK(near(shrunk->width, 10)); // nothing but its padding across
            CHECK(near(stated->width, 50) && near(stated->height, 30));
            CHECK(near(inline_only->height, 100)); // the block axis is not contained
        }
        // content-visibility: hidden sizes the box as size containment does
        // and keeps nothing inside it to be painted.
        layout::Fragment const* const skipped = box("skipped");
        if (CHECK(skipped)) {
            CHECK(near(skipped->width, 40) && near(skipped->height, 25));
            CHECK(skipped->children.empty());
        }
        CHECK(box("inside") == nullptr);
    }

    // Nothing here measures containers: a page with no query reads none.
    {
        auto const page = open("<!doctype html><p style='container-type: size'>x</p>");
        CHECK(!page->set->reads_containers());
    }

    return sashfold::test::report("container_queries");
}
