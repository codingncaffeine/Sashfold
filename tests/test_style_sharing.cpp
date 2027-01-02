#include "Test.h"

#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "text/FontManager.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Styles shared between elements against every element's own cascade: a
// page of repeated rows is resolved with sharing off and with it on, whole
// and then update by update as the page changes, and the two must agree in
// every field of every element. The rows hold what a cascade can read
// besides its declarations and the values its parent hands down — style
// attributes, presentational hints, controls, values inherited by keyword,
// keywords that roll the cascade back, lengths of the root's font, of the
// viewport and of a font's face, a declared language, custom properties —
// so a style shared where it should not be shows as a difference.

using namespace sashfold;

namespace {

constexpr std::string_view sheet = R"(
html { font-size: 16px; color: rgb(10, 20, 30) }
html.big { font-size: 24px }
body { margin: 0 }
.rows { --accent: rgb(1, 2, 3); --gap: 4px }
.holder { font-size: 15px }
.unit { width: 10rem; height: 5vw; margin-left: 2rem }
.row { padding: var(--gap); border: 1px solid rgb(9, 9, 9); font-size: 15px }
.row:nth-child(3n) { background-color: rgb(240, 240, 240); --accent: rgb(90, 80, 70) }
.row.on { color: rgb(200, 0, 0); font-size: 18px; --gap: 9px }
.row .title { font-weight: bold; color: var(--accent); margin-left: 1.5em }
.row .title::before { content: ">"; color: rgb(0, 0, 200); margin-right: 0.5em }
.row .meta { font-size: 0.8em; letter-spacing: 0.1em; width: 10rem; height: 5vw }
.row .meta span { text-indent: 2ch; margin-left: 1ex }
.row .meta::after { content: "."; padding-left: 1rem }
.frame { border: 3px dotted rgb(5, 6, 7); background-color: rgb(4, 5, 6) }
.frame.alt { border: 5px solid rgb(200, 0, 0); background-color: rgb(40, 50, 60) }
.frame > .inner { border: inherit; background-color: inherit }
.row .plain { all: revert }
.row .rolled { color: revert-layer; display: revert }
.row button { font: inherit; border: 2px solid rgb(1, 1, 1) }
.row input { padding: 3px }
.row input.bare { border: 0 }
.row li { list-style-type: square }
.row [lang] { font-style: italic }
.row .deep span span { text-decoration: underline; color: inherit }
.row a:any-link { color: rgb(0, 0, 238) }
)";

std::string page_of(std::size_t rows)
{
    std::string html = "<!doctype html><html><head></head><body>";
    // Boxes sized by the root's font and by the viewport, under a parent
    // that hands them the same values whatever those two are (a font size
    // of its own, no custom property anywhere above): only the lengths
    // themselves tell a style kept before a change from one made after.
    html += "<div class=holder>";
    for (std::size_t i = 0; i < 12; ++i)
        html += "<div class=unit>unit</div>";
    html += "</div><div class=rows>";
    for (std::size_t i = 0; i < rows; ++i) {
        html += "<div class=\"row" + std::string(i % 5 == 0 ? " on" : "") + "\">";
        html += "<div class=title>Title</div>";
        html += "<div class=meta>meta <span>one</span> <span>two</span></div>";
        // A style attribute many rows say alike, and one each says its own way.
        html += "<div class=same style=\"margin-top: 2px; color: rgb(1, 100, 1)\">same</div>";
        html += "<div class=own style=\"margin-top: " + std::to_string(i % 7) + "px\">own</div>";
        // Presentational hints.
        html += "<table width=200 cellpadding=3><tr><td align=center bgcolor=\"#eeeeee\">cell</td><td>cell</td></tr></table>";
        // What the inner box takes by keyword is not what its parent hands
        // down: two frames alike in everything inherited differ in it.
        html += "<div class=\"frame" + std::string(i % 3 == 1 ? " alt" : "") + "\"><div class=inner>inner <b>bold</b></div></div>";
        html += "<div class=plain>plain</div><span class=rolled>rolled</span>";
        html += "<button>press</button><input value=text><input class=bare value=text><input type=checkbox>";
        html += "<ul><li>item</li><li>item</li></ul>";
        html += "<p lang=" + std::string(i % 2 == 0 ? "en" : "de") + ">said <i>so</i></p>";
        html += "<div class=deep><span>a <span>b <span>c</span></span></span></div>";
        html += "<a href=\"https://example.test/\">link</a>";
        html += "</div>";
    }
    html += "</div></body></html>";
    return html;
}

void collect(dom::Node& node, std::vector<dom::Element*>& out)
{
    if (node.is_element())
        out.push_back(static_cast<dom::Element*>(&node));
    for (dom::Node* child : node.children())
        collect(*child, out);
}

void toggle_class(dom::Element& element, std::string_view name)
{
    std::vector<dom::Attr>& attributes = element.attributes();
    for (dom::Attr& attribute : attributes) {
        if (attribute.local_name != "class")
            continue;
        std::string const padded = " " + attribute.value + " ";
        std::string const token = " " + std::string(name) + " ";
        if (std::size_t const at = padded.find(token); at != std::string::npos) {
            std::string const rest = padded.substr(0, at) + " " + padded.substr(at + token.size());
            std::size_t const first = rest.find_first_not_of(' ');
            std::size_t const last = rest.find_last_not_of(' ');
            attribute.value = first == std::string::npos ? "" : rest.substr(first, last - first + 1);
        } else {
            attribute.value = attribute.value.empty() ? std::string(name) : attribute.value + " " + std::string(name);
        }
        return;
    }
    attributes.push_back(dom::Attr { "class", std::string(name), "", "" });
}

// The first element and field in which two resolutions of one document
// differ; nothing when they agree.
std::string difference(std::vector<dom::Element*> const& elements, css::StyleMap const& a, css::StyleMap const& b)
{
    if (a.size() != b.size())
        return "one holds " + std::to_string(a.size()) + " styles, the other " + std::to_string(b.size());
    for (dom::Element const* element : elements) {
        auto const left = a.find(element);
        auto const right = b.find(element);
        if ((left == a.end()) != (right == b.end()))
            return "<" + element->local_name() + "> is styled in one alone";
        if (left == a.end())
            continue;
        if (std::optional<std::string_view> const field = css::first_style_difference(left->second, right->second))
            return "<" + element->local_name() + "> differs in " + std::string(*field);
    }
    return {};
}

struct Kept {
    css::StyleMap styles;
    css::StyleRecord record;
};

// Each element's own cascade, from scratch: what every other answer is held to.
css::StyleMap unshared(dom::Document const& document, css::StyleSet const& set)
{
    css::set_style_sharing(0);
    css::StyleMap styles = css::resolve_styles(document, set);
    css::set_style_sharing(1);
    return styles;
}

void whole_resolutions()
{
    auto document = html::parse_document(std::string_view(page_of(60)));
    std::vector<dom::Element*> elements;
    collect(*document, elements);
    css::StyleSet const set(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });

    css::StyleMap const own = unshared(*document, set);
    css::StyleSharingCounts const before = css::style_sharing_counts();
    css::StyleMap const shared = css::resolve_styles(*document, set);
    css::StyleSharingCounts const after = css::style_sharing_counts();
    CHECK_EQ(difference(elements, own, shared), std::string());
    // The rows are alike: most cascades were another row's. (A page where
    // none were would pass the comparison above by sharing nothing.)
    CHECK(after.shared - before.shared > elements.size() / 2);
    CHECK(after.kept - before.kept < elements.size() / 2);

    // The check built into the resolver: every shared style against the
    // element's own cascade.
    css::set_style_sharing(2);
    css::StyleMap const checked = css::resolve_styles(*document, set);
    css::set_style_sharing(1);
    CHECK_EQ(css::style_sharing_counts().wrong, after.wrong);
    CHECK_EQ(difference(elements, own, checked), std::string());
}

// Updates, the kept styles of one serving the next: after each change the
// styles brought up to date are what every element's own cascade comes to.
void updates()
{
    auto document = html::parse_document(std::string_view(page_of(40)));
    std::vector<dom::Element*> elements;
    collect(*document, elements);
    css::StyleSet set(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
    Kept kept;
    css::update_styles(*document, set, kept.styles, kept.record);
    CHECK_EQ(difference(elements, unshared(*document, set), kept.styles), std::string());

    dom::Element* root = nullptr;
    std::vector<dom::Element*> rows;
    for (dom::Element* element : elements) {
        if (element->is_html("html"))
            root = element;
        if (dom::Attr const* const classes = element->find_attribute("class");
            classes && (classes->value == "row" || classes->value.starts_with("row ")))
            rows.push_back(element);
    }
    CHECK(root != nullptr);
    CHECK(rows.size() == 40);

    // A row turned on: its subtree is computed again, under another font
    // size and other custom properties than the styles kept for its kind.
    css::StyleSharingCounts const before = css::style_sharing_counts();
    toggle_class(*rows[1], "on");
    toggle_class(*rows[2], "on");
    css::RestyleOutcome const turned = css::update_styles(*document, set, kept.styles, kept.record);
    CHECK(!turned.whole);
    CHECK_EQ(difference(elements, unshared(*document, set), kept.styles), std::string());
    // (Rows 0 and 5 were on already: the two take what those were given.)
    CHECK(css::style_sharing_counts().shared > before.shared);

    // The root's font size: what every rem length is of. The styles kept
    // before it changed are of the old one. (The rows set a font size of
    // their own, so what is in them is handed down the same values as
    // before: nothing but the rem itself tells the two apart.)
    toggle_class(*root, "big");
    css::update_styles(*document, set, kept.styles, kept.record);
    CHECK_EQ(difference(elements, unshared(*document, set), kept.styles), std::string());
    toggle_class(*rows[3], "on");
    css::update_styles(*document, set, kept.styles, kept.record);
    CHECK_EQ(difference(elements, unshared(*document, set), kept.styles), std::string());

    // The viewport: what every vw length is of.
    set.set_viewport(640, 480);
    css::update_styles(*document, set, kept.styles, kept.record);
    CHECK_EQ(difference(elements, unshared(*document, set), kept.styles), std::string());
    toggle_class(*rows[4], "on");
    css::update_styles(*document, set, kept.styles, kept.record);
    CHECK_EQ(difference(elements, unshared(*document, set), kept.styles), std::string());

    // A style attribute written anew on one element, then the same text on
    // another: the second cascades the declarations the first did.
    for (dom::Element* element : elements) {
        if (dom::Attr const* const classes = element->find_attribute("class"); classes && classes->value == "own") {
            for (dom::Attr& attribute : element->attributes()) {
                if (attribute.local_name == "style")
                    attribute.value = "margin-top: 11px; border: inherit";
            }
        }
    }
    css::update_styles(*document, set, kept.styles, kept.record);
    CHECK_EQ(difference(elements, unshared(*document, set), kept.styles), std::string());
    CHECK_EQ(css::check_incremental(*document, set, kept.styles).value_or(""), std::string());
}

}

// A custom property a rule sets on many elements is one object for all of
// them, tokens and all: what a sheet that sets forty on every element would
// otherwise cost each element forty times. So is one that refers to another,
// for the elements that read it from the same inherited set.
void custom_properties_are_shared()
{
    auto document = html::parse_document(std::string_view(
        "<html><body><ul><li class=a>one</li><li class=a>two</li><li class=a>three</li></ul><ol><li class=a>other</li></ol></body></html>"));
    std::vector<dom::Element*> elements;
    collect(*document, elements);
    css::StyleSet const set(std::vector<css::SheetSource> { { std::string(
        "ul { --base: 4px } ol { --base: 9px } .a { --plain: rgb(1, 2, 3) calc(1px + 2px); --reads: var(--base) solid }"), std::nullopt } });
    std::vector<css::ComputedStyle const*> items;
    css::StyleMap const styles = unshared(*document, set);
    for (dom::Element* const element : elements) {
        if (element->is_html("li"))
            items.push_back(&styles.at(element));
    }
    CHECK_EQ(items.size(), std::size_t { 4 });
    if (items.size() != 4)
        return;
    for (css::ComputedStyle const* const item : items) {
        CHECK(item->custom != nullptr);
        if (!item->custom)
            return;
    }
    auto const value = [&](std::size_t item, std::string_view name) { return items[item]->custom->find(name); };
    // The plain one: the same tokens for all four.
    CHECK(value(0, "--plain") != nullptr);
    CHECK(value(0, "--plain") == value(1, "--plain"));
    CHECK(value(0, "--plain") == value(2, "--plain"));
    CHECK(value(0, "--plain") == value(3, "--plain"));
    // The one that reads --base: shared under the same list, and another
    // under the other list, whose --base is another.
    CHECK(value(0, "--reads") != nullptr);
    CHECK(value(0, "--reads") == value(1, "--reads"));
    CHECK(value(0, "--reads") == value(2, "--reads"));
    CHECK(value(3, "--reads") != nullptr);
    CHECK(value(0, "--reads") != value(3, "--reads"));
    if (value(0, "--reads") && value(3, "--reads")) {
        CHECK((*value(0, "--reads"))[0].token().numeric_value == 4);
        CHECK((*value(3, "--reads"))[0].token().numeric_value == 9);
    }
}

int main()
{
    text::FontManager::instance().set_system_fonts(false);
    whole_resolutions();
    updates();
    custom_properties_are_shared();
    return test::report("test_style_sharing");
}
