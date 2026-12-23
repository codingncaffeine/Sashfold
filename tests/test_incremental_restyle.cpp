#include "Test.h"

#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "text/FontManager.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Incremental restyling against the resolver's own from-scratch answer: a
// large page is changed at random, one mutation at a time, and after each
// one the kept styles are brought up to date and compared field by field
// with a whole resolution. Zero differences, and far fewer elements
// computed than the page holds when the change is local.

using namespace sashfold;

namespace {

// A fixed sequence, the same on every machine and standard library.
struct Sequence {
    std::uint64_t state;
    std::uint32_t next()
    {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return static_cast<std::uint32_t>(state >> 16);
    }
    std::size_t below(std::size_t n) { return n == 0 ? 0 : next() % n; }
};

constexpr std::string_view page_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px; --accent: rgb(1, 2, 3) }
body.scroll { overflow: auto }
html.wide body { margin: 20px }
.box { padding: 2px; border: 1px solid rgb(9, 9, 9) }
.box.on { color: rgb(200, 0, 0); font-size: 18px }
.on .leaf { text-decoration: underline }
.group > .leaf { margin-left: 3px }
.leaf + .leaf { margin-top: 1px }
.leaf ~ .tail { padding-left: 4px }
.row:nth-child(3n) { background-color: rgb(240, 240, 240) }
.row:first-child { border-top: 2px solid rgb(0, 0, 255) }
[data-k] { outline-color: red; letter-spacing: 1px }
[data-k="2"] { word-spacing: 2px }
.themed { --accent: rgb(90, 80, 70) }
.leaf { color: var(--accent) }
.frame { border: 3px dotted rgb(5, 6, 7) }
.frame > .inner { border: inherit }
.e:empty { background-color: rgb(1, 1, 1) }
a:hover { color: rgb(255, 0, 255) }
#hero { font-weight: bold }
#hero .leaf { font-style: italic }
li.pick { color: rgb(0, 128, 0) }
)";

// The features tested elsewhere hidden in arguments, attributes tested on
// ancestors and siblings, counts of siblings `of S`, and the last child.
constexpr std::string_view argument_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
:not(.on) > .leaf { color: rgb(0, 90, 0) }
:is(.themed, #hero) .row > .tail { font-weight: bold }
.group:where(.on) .leaf { font-size: 19px }
[data-k="1"] ~ .row { padding-left: 5px }
[data-k] .leaf:last-child { margin-right: 2px }
.row:nth-child(2 of .on) { margin-top: 4px }
.leaf:not(.row .pick) { letter-spacing: 1px }
a:any-link .leaf { color: rgb(1, 1, 200) }
.frame > * { border: inherit }
li.pick { color: rgb(0, 128, 0) }
.row:last-child .tail { padding-bottom: 3px }
)";

// :has() tested on the subject, or on an anchor above it, with descendants
// and children in its arguments — and siblings among those: what a change
// inside an element turns, among inherited and own properties, through :is()
// and :not().
constexpr std::string_view has_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
.group:has(.on) { color: rgb(200, 0, 0) }
.group:has(> .row > .leaf.pick) { padding-left: 6px }
div:has([data-k="2"]) { font-size: 17px }
:is(.box, .row):has(#hero) { border-top: 1px solid rgb(0, 0, 9) }
.row:not(:has(.leaf)) { margin-top: 2px }
.row:has(.e:empty) { letter-spacing: 1px }
body:has(.frame .inner) { word-spacing: 3px }
.leaf { color: inherit }
.group:has(.on) .leaf { font-style: italic }
.row:has(> .tail.pick) > .leaf { word-spacing: 1px }
.row:has(.leaf + .tail.pick) { padding-right: 2px }
.group:has(.leaf.on ~ .tail) .tail { margin-left: 1px }
.group:not(:has(.leaf.on)) .tail { text-indent: 2px }
.box:is(:has(> .row.pick), .frame) > .row { padding-bottom: 1px }
)";

// :has() starting beside the element (+ and ~ first in its argument), on
// the subject and on an anchor, through :is() and :not(), reaching into the
// later siblings: what a change after an element among its siblings, or
// inside one of those, turns.
// :has() on an anchor that names nothing — any element — the shape a
// page's components write (`:has(> [aria-hidden=true] .host) [dialog]`):
// an ancestor's subtree is computed again only when its answer turned.
constexpr std::string_view has_any_anchor_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
:has(> .row > .leaf.on) .tail { margin-left: 3px }
:has(> .on) > .leaf { font-style: italic }
:has(.pick .leaf) .row { padding-left: 4px }
:not(:has(.on)) > .tail { text-indent: 2px }
:has(> [data-k="2"] .leaf) [data-k] { word-spacing: 2px }
:has(.e:empty) .group { letter-spacing: 1px }
.leaf { color: inherit }
)";

constexpr std::string_view has_sibling_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
.row:has(+ .row.on) { color: rgb(200, 0, 0) }
.leaf:has(~ .tail.pick) { padding-left: 6px }
.row:has(+ .row .leaf.on) { font-size: 17px }
div:not(:has(+ [data-k="2"])) { letter-spacing: 1px }
:is(.box, .row):has(~ #hero) { border-top: 1px solid rgb(0, 0, 9) }
.row:has(+ .row.pick) .leaf { word-spacing: 1px }
.leaf:has(+ .e:empty) { text-indent: 2px }
.row:has(.leaf.on) + .row { padding-top: 3px }
.leaf { color: inherit }
)";

// The same reaching every later sibling and all inside it: a change after
// an anchor (or inside one) computes those again, which on this page is
// much of it — less than a whole restyle each, and exact.
constexpr std::string_view has_every_sibling_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
.group:has(~ .group .on) > .row { margin-left: 1px }
.group:has(> .row.pick) ~ .group .leaf { margin-right: 1px }
.leaf { color: inherit }
)";

// ::first-letter on blocks, handed down the chain of first block children,
// with classes that make a box a flex container, take it out of the flow or
// out of the tree: what an update must hand down again.
constexpr std::string_view first_letter_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
.group::first-letter { color: rgb(200, 0, 0) }
.box.on::first-letter { font-size: 20px }
.row::first-letter { text-transform: uppercase }
.leaf.pick { float: left }
.row.pick { display: flex }
.tail.on { display: none }
.group.pick { position: absolute }
)";

// The states a pointer and the focus set, tested on the element itself, on
// an ancestor and on an earlier sibling (selectors-4 §9).
constexpr std::string_view state_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
.leaf:hover { color: rgb(1, 0, 0) }
.group:hover .tail { font-weight: bold }
.row:active > .leaf { padding-left: 3px }
.row:focus-within .tail { color: rgb(0, 2, 0) }
.leaf:focus + .leaf { color: rgb(0, 0, 3) }
.group:focus-visible { padding-top: 4px }
.box:not(:hover) > .row { margin-left: 1px }
:is(.frame:hover, .group:active) .inner { text-indent: 5px }
.leaf:hover ~ .tail { letter-spacing: 1px }
)";

// Places and siblings read on a compound above the subject: a child coming
// or going reaches into the siblings that compound can match, by its
// feature, and only those.
constexpr std::string_view places_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
.row:nth-child(odd) .leaf { color: rgb(200, 0, 0) }
.row:first-child + .row > .tail { padding-left: 3px }
.frame:last-child .inner { margin-top: 2px }
.leaf + .tail { font-weight: bold }
ul:nth-of-type(1) li { letter-spacing: 1px }
.row ~ .frame .inner { text-indent: 4px }
[data-k] + .row .leaf { word-spacing: 2px }
li:first-child:not(.pick) { color: rgb(0, 9, 0) }
.row:nth-child(even)::first-letter { color: rgb(0, 0, 200) }
.leaf + .tail::first-line { letter-spacing: 2px }
)";

// :empty on the subject, on an earlier sibling and above the subject: a
// child or text coming or going flips it for the element that holds them.
constexpr std::string_view empty_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
.e:empty { background-color: rgb(1, 1, 1) }
.leaf:empty { padding-left: 2px }
.row:not(:empty) { margin-top: 1px }
.e:empty + .tail { color: rgb(0, 100, 0) }
.leaf:empty ~ .tail { letter-spacing: 1px }
)";

constexpr std::string_view empty_above_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
.row:empty { background-color: rgb(1, 1, 1) }
.group:not(:empty) > .row .leaf { word-spacing: 2px }
.box:has(.e:empty) .tail { text-indent: 3px }
)";

constexpr std::string_view extra_sheet = R"(
.leaf { background-color: rgb(3, 3, 3) }
.group { padding-top: 7px }
)";

struct Page {
    std::unique_ptr<dom::Document> document;
    dom::Element* body = nullptr;
    std::vector<dom::Element*> elements; // every element made, in the tree or not
};

dom::Element* make(dom::Document& document, std::string_view tag, std::string_view classes)
{
    dom::Element* element = document.create<dom::Element>(std::string(dom::ns::html), std::string(tag));
    if (!classes.empty())
        element->attributes().push_back(dom::Attr { "class", std::string(classes), "", "" });
    return element;
}

dom::Text* make_text(dom::Document& document, std::string_view text)
{
    dom::Text* node = document.create<dom::Text>();
    node->data = std::string(text);
    return node;
}

dom::Element* find_body(dom::Node& node)
{
    if (node.is_element() && static_cast<dom::Element&>(node).is_html("body"))
        return static_cast<dom::Element*>(&node);
    for (dom::Node* child : node.children()) {
        if (dom::Element* found = find_body(*child))
            return found;
    }
    return nullptr;
}

std::size_t count_elements(dom::Node const& node)
{
    std::size_t count = node.is_element() ? 1 : 0;
    for (dom::Node const* child : node.children())
        count += count_elements(*child);
    return count;
}

// A group: a box holding rows, each row a few leaves with text, a tail,
// now and then an empty element, a framed pair, a list.
dom::Element* make_group(Page& page, Sequence& random, int index)
{
    dom::Document& document = *page.document;
    dom::Element* group = make(document, "div", index % 5 == 0 ? "box group themed" : "box group");
    page.elements.push_back(group);
    for (int r = 0; r < 6; ++r) {
        dom::Element* row = make(document, "div", "row");
        page.elements.push_back(row);
        group->append_child(*row);
        int const leaves = 2 + static_cast<int>(random.below(3));
        for (int l = 0; l < leaves; ++l) {
            dom::Element* leaf = make(document, "span", "leaf");
            page.elements.push_back(leaf);
            leaf->append_child(*make_text(document, "word"));
            row->append_child(*leaf);
        }
        dom::Element* tail = make(document, "b", "tail");
        page.elements.push_back(tail);
        row->append_child(*tail);
        if (r == 2) {
            dom::Element* empty = make(document, "i", "e");
            page.elements.push_back(empty);
            row->append_child(*empty);
        }
    }
    if (index % 4 == 1) {
        dom::Element* frame = make(document, "div", "frame");
        dom::Element* inner = make(document, "p", "inner");
        page.elements.push_back(frame);
        page.elements.push_back(inner);
        inner->append_child(*make_text(document, "framed"));
        frame->append_child(*inner);
        group->append_child(*frame);
    }
    if (index % 6 == 3) {
        dom::Element* list = make(document, "ul", "");
        page.elements.push_back(list);
        for (int i = 0; i < 3; ++i) {
            dom::Element* item = make(document, "li", "");
            page.elements.push_back(item);
            item->append_child(*make_text(document, "item"));
            list->append_child(*item);
        }
        group->append_child(*list);
    }
    if (index % 7 == 2) {
        dom::Element* auto_dir = make(document, "p", "");
        auto_dir->attributes().push_back(dom::Attr { "dir", "auto", "", "" });
        auto_dir->append_child(*make_text(document, "left to right"));
        page.elements.push_back(auto_dir);
        group->append_child(*auto_dir);
    }
    return group;
}

Page make_page(std::size_t at_least)
{
    Page page;
    page.document = html::parse_document(std::string_view("<!doctype html><html><head></head><body></body></html>"));
    page.body = find_body(*page.document);
    Sequence random { 0x5a5f01d5u };
    int index = 0;
    while (count_elements(*page.document) < at_least)
        page.body->append_child(*make_group(page, random, index++));
    return page;
}

bool connected_and_movable(dom::Element const* element)
{
    if (!element->is_connected())
        return false;
    return !element->is_html("html") && !element->is_html("head") && !element->is_html("body");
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
            std::size_t first = rest.find_first_not_of(' ');
            std::size_t last = rest.find_last_not_of(' ');
            attribute.value = first == std::string::npos ? "" : rest.substr(first, last - first + 1);
        } else {
            attribute.value = attribute.value.empty() ? std::string(name) : attribute.value + " " + std::string(name);
        }
        return;
    }
    attributes.push_back(dom::Attr { "class", std::string(name), "", "" });
}

void set_attribute(dom::Element& element, std::string_view name, std::string value)
{
    for (dom::Attr& attribute : element.attributes()) {
        if (attribute.local_name == name) {
            attribute.value = std::move(value);
            return;
        }
    }
    element.attributes().push_back(dom::Attr { std::string(name), std::move(value), "", "" });
}

void remove_attribute(dom::Element& element, std::string_view name)
{
    std::vector<dom::Attr>& attributes = element.attributes();
    std::erase_if(attributes, [name](dom::Attr const& attribute) { return attribute.local_name == name; });
}

dom::Text* first_text(dom::Node& node)
{
    for (dom::Node* child : node.children()) {
        if (child->is_text())
            return static_cast<dom::Text*>(child);
        if (dom::Text* found = first_text(*child))
            return found;
    }
    return nullptr;
}

// One kept map and its record, as the shell and a script's questions each
// keep their own over the same document.
struct Kept {
    css::StyleMap styles;
    css::StyleRecord record;
};

struct Step {
    css::RestyleOutcome outcome;
    std::optional<std::string> difference;
};

Step update_and_check(dom::Document const& document, css::StyleSet const& set, Kept& kept)
{
    Step step;
    step.outcome = css::update_styles(document, set, kept.styles, kept.record);
    step.difference = css::check_incremental(document, set, kept.styles);
    return step;
}

void random_mutations(std::string_view sheet, std::uint64_t seed, std::size_t share = 4)
{
    Page page = make_page(3000);
    std::size_t const size = count_elements(*page.document);
    CHECK(size >= 3000);
    auto set = std::make_unique<css::StyleSet>(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
    Kept shell;
    Kept script;
    Step first = update_and_check(*page.document, *set, shell);
    CHECK(first.outcome.whole);
    CHECK_EQ(first.outcome.computed, size);
    CHECK_EQ(first.difference.value_or(""), std::string());

    Sequence random { seed };
    std::size_t differences = 0;
    std::size_t computed_total = 0;
    std::size_t whole_updates = 0;
    std::string whole_reasons;
    std::string first_difference;
    int const steps = 300;
    for (int step = 0; step < steps; ++step) {
        std::vector<dom::Element*> live;
        for (dom::Element* element : page.elements) {
            if (element->is_connected())
                live.push_back(element);
        }
        dom::Element& target = *live[random.below(live.size())];
        bool sheet_step = false;
        switch (random.below(11)) {
        case 0:
            toggle_class(target, "on");
            break;
        case 1:
            toggle_class(target, random.below(2) ? "leaf" : "themed");
            break;
        case 2:
            if (random.below(3) == 0)
                remove_attribute(target, "id");
            else
                set_attribute(target, "id", random.below(4) == 0 ? "hero" : "n" + std::to_string(step));
            break;
        case 3:
            set_attribute(target, "style", "font-size: " + std::to_string(10 + random.below(10)) + "px; --accent: rgb(" + std::to_string(random.below(255)) + ", 0, 0)");
            break;
        case 4: {
            // A new subtree, anywhere below the body.
            dom::Element* group = make_group(page, random, static_cast<int>(random.below(40)));
            dom::Node* parent = connected_and_movable(&target) ? target.parent() : page.body;
            parent->insert_before(*group, connected_and_movable(&target) ? &target : nullptr);
            break;
        }
        case 5:
            if (connected_and_movable(&target))
                target.remove();
            break;
        case 6:
            // A subtree moved elsewhere.
            if (connected_and_movable(&target) && live.size() > 1) {
                dom::Element* to = live[random.below(live.size())];
                bool inside = false;
                for (dom::Node const* up = to; up; up = up->parent())
                    inside = inside || up == &target;
                if (!inside && !to->is_html("html") && !to->is_html("head"))
                    to->append_child(target);
            }
            break;
        case 7: {
            // Text: some changed, some emptied, some given right-to-left words.
            if (dom::Text* text = first_text(target)) {
                std::size_t const pick = random.below(3);
                text->data = pick == 0 ? "" : pick == 1 ? "changed" : "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d";
                text->mark_style_data();
            } else {
                target.append_child(*make_text(*page.document, "new text"));
            }
            break;
        }
        case 8: {
            // The pointer moves, a button goes down or up, the focus moves:
            // the document's states, which the selectors read.
            std::size_t const pick = random.below(5);
            if (pick == 0)
                page.document->set_hovered(&target);
            else if (pick == 1)
                page.document->set_active(random.below(2) ? &target : nullptr);
            else if (pick == 2)
                page.document->set_focused(random.below(4) ? &target : nullptr, random.below(2) == 0);
            else if (random.below(2))
                set_attribute(target, "data-k", std::to_string(random.below(3)));
            else
                remove_attribute(target, "data-k");
            break;
        }
        case 9:
            if (random.below(4) == 0)
                toggle_class(*page.body, "scroll");
            else if (random.below(3) == 0)
                toggle_class(static_cast<dom::Element&>(*page.body->parent()), "wide");
            else
                toggle_class(target, "row");
            break;
        case 10:
            toggle_class(target, "pick");
            break;
        }
        if (step == 150) {
            // A sheet arrives: the set is built again, and everything with it.
            set = std::make_unique<css::StyleSet>(std::vector<css::SheetSource> {
                { std::string(sheet), std::nullopt }, { std::string(extra_sheet), std::nullopt } });
            sheet_step = true;
        }
        Step const result = update_and_check(*page.document, *set, shell);
        computed_total += result.outcome.computed;
        whole_updates += result.outcome.whole ? 1 : 0;
        if (result.outcome.whole)
            whole_reasons += std::string(whole_reasons.empty() ? "" : "; ") + std::string(result.outcome.reason);
        if (result.difference) {
            ++differences;
            if (first_difference.empty())
                first_difference = "step " + std::to_string(step) + ": " + *result.difference;
        }
        if (sheet_step) {
            CHECK(result.outcome.whole);
            CHECK_EQ(result.outcome.computed, count_elements(*page.document));
        }
        // The second holder looks now and then, so that it sees many
        // changes at once, some of them undone again.
        if (step % 7 == 3) {
            Step const other = update_and_check(*page.document, *set, script);
            if (other.difference) {
                ++differences;
                if (first_difference.empty())
                    first_difference = "step " + std::to_string(step) + " (second holder): " + *other.difference;
            }
        }
    }
    CHECK_EQ(first_difference, std::string());
    CHECK_EQ(differences, std::size_t(0));
    std::size_t const final_size = count_elements(*page.document);
    std::cout << "  " << steps << " mutations over " << final_size << " elements: " << computed_total
              << " computed in all, " << whole_updates << " whole (" << whole_reasons << ")\n";
    // Most of the changes are local: far less than a whole restyle each
    // (a `share` of one: less than whole, for sheets that reach far).
    CHECK(computed_total < static_cast<std::size_t>(steps) * final_size / share);
}

// The bounds, each measured on a fresh page: a leaf's class, the root's
// class, and a new set.
void bounds()
{
    Page page = make_page(3000);
    std::size_t const size = count_elements(*page.document);
    css::StyleSet set(std::vector<css::SheetSource> { { std::string(page_sheet), std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);

    // Nothing changed: nothing computed.
    Step const idle = update_and_check(*page.document, set, kept);
    CHECK(!idle.outcome.whole);
    CHECK_EQ(idle.outcome.computed, std::size_t(0));
    CHECK_EQ(idle.difference.value_or(""), std::string());

    // A leaf's class: the leaf, and through + and ~ its siblings after it.
    dom::Element* leaf = nullptr;
    for (dom::Element* element : page.elements) {
        if (element->is_html("span") && element->parent() && element->parent()->children().front() == element) {
            leaf = element;
            break;
        }
    }
    CHECK(leaf != nullptr);
    std::size_t after = 0;
    bool past = false;
    for (dom::Node const* sibling : leaf->parent()->children()) {
        if (past)
            after += count_elements(*sibling);
        past = past || sibling == leaf;
    }
    toggle_class(*leaf, "on");
    Step const local = update_and_check(*page.document, set, kept);
    CHECK(!local.outcome.whole);
    CHECK(local.outcome.computed >= 1);
    CHECK(local.outcome.computed <= 1 + after);
    CHECK(local.outcome.computed <= 8);
    CHECK_EQ(local.difference.value_or(""), std::string());

    // A text change in a leaf: the sheet reads :empty, so the leaf holding
    // the text is its own change, and it reaches the siblings after it.
    dom::Text* text = first_text(*leaf);
    text->data = "other";
    text->mark_style_data();
    Step const worded = update_and_check(*page.document, set, kept);
    CHECK(worded.outcome.computed >= 1);
    CHECK(worded.outcome.computed <= 1 + after);
    CHECK_EQ(worded.difference.value_or(""), std::string());

    // A text change in a sheet without :empty or dir=auto computes nothing.
    css::StyleSet plain(std::vector<css::SheetSource> { { ".leaf { color: red }", std::nullopt } });
    Kept plain_kept;
    update_and_check(*page.document, plain, plain_kept);
    text->data = "again";
    text->mark_style_data();
    Step const unread = update_and_check(*page.document, plain, plain_kept);
    CHECK(!unread.outcome.whole);
    CHECK_EQ(unread.outcome.computed, std::size_t(0));
    CHECK_EQ(unread.difference.value_or(""), std::string());
    // The first holder has not seen that text change yet, and does now.
    Step const caught_up = update_and_check(*page.document, set, kept);
    CHECK(caught_up.outcome.computed >= 1);
    CHECK_EQ(caught_up.difference.value_or(""), std::string());

    // The root's class reaches what the selectors testing it name, and no
    // further: `html.wide body` names the body, which changes nothing it
    // hands down.
    dom::Element& html = static_cast<dom::Element&>(*page.body->parent());
    toggle_class(html, "wide");
    Step const root = update_and_check(*page.document, set, kept);
    CHECK(!root.outcome.whole);
    CHECK_EQ(root.outcome.computed, std::size_t(2));
    CHECK_EQ(root.difference.value_or(""), std::string());

    // `.on .leaf` names every leaf: the root and each leaf.
    std::size_t leaves = 0;
    for (dom::Element const* element : page.elements) {
        dom::Attr const* classes = element->find_attribute("class");
        leaves += element->is_connected() && classes && (" " + classes->value + " ").find(" leaf ") != std::string::npos ? 1 : 0;
    }
    toggle_class(html, "on");
    Step const named = update_and_check(*page.document, set, kept);
    CHECK(!named.outcome.whole);
    CHECK_EQ(named.outcome.computed, 1 + leaves);
    CHECK_EQ(named.difference.value_or(""), std::string());

    // A class the rules test on ancestors of any element at all: the root
    // and everything in it.
    css::StyleSet wide(std::vector<css::SheetSource> { { ".all * { color: red }", std::nullopt } });
    Kept wide_kept;
    update_and_check(*page.document, wide, wide_kept);
    toggle_class(html, "all");
    Step const everything = update_and_check(*page.document, wide, wide_kept);
    CHECK(!everything.outcome.whole);
    CHECK_EQ(everything.outcome.computed, size);
    CHECK_EQ(everything.difference.value_or(""), std::string());

    // A new viewport is another state of the set: everything.
    set.set_viewport(640, 480);
    Step const resized = update_and_check(*page.document, set, kept);
    CHECK(resized.outcome.whole);
    CHECK_EQ(resized.outcome.computed, size);
    CHECK_EQ(resized.difference.value_or(""), std::string());

    // The document asking for everything (the fonts it is measured in).
    page.document->mark_style_everything();
    Step const asked = update_and_check(*page.document, set, kept);
    CHECK(asked.outcome.whole);
    CHECK_EQ(asked.difference.value_or(""), std::string());
}

// The cases that read more than the element and its ancestors, one by one.
void reaches()
{
    auto document = html::parse_document(std::string_view(R"(<!doctype html><html><head></head><body>
<div id=frame class=frame><p id=inner class=inner>x</p></div>
<div id=holder><i id=empty class=e></i></div>
<p id=auto dir=auto><span id=words>abc</span></p>
<ol id=list><li id=one>a</li><li id=two>b</li></ol>
<div id=sib><span id=s1 class=leaf>a</span><span id=s2 class=leaf>b</span><b id=s3 class=tail>c</b></div>
</body></html>)"));
    auto by_id = [&](std::string_view id) -> dom::Element* {
        std::vector<dom::Node*> pending { document.get() };
        while (!pending.empty()) {
            dom::Node* node = pending.back();
            pending.pop_back();
            if (node->is_element()) {
                dom::Attr const* attribute = static_cast<dom::Element*>(node)->find_attribute("id");
                if (attribute && attribute->value == id)
                    return static_cast<dom::Element*>(node);
            }
            for (dom::Node* child : node->children())
                pending.push_back(child);
        }
        return nullptr;
    };
    css::StyleSet set(std::vector<css::SheetSource> { { std::string(page_sheet), std::nullopt } });
    Kept kept;
    update_and_check(*document, set, kept);

    // `border: inherit` reads a property that does not inherit.
    toggle_class(*by_id("frame"), "frame");
    Step const inherit = update_and_check(*document, set, kept);
    CHECK_EQ(inherit.difference.value_or(""), std::string());

    // :empty: an element made non-empty by text alone.
    by_id("empty")->append_child(*make_text(*document, "now"));
    Step const filled = update_and_check(*document, set, kept);
    CHECK_EQ(filled.difference.value_or(""), std::string());

    // dir=auto: the direction follows text deep inside.
    dom::Text* words = first_text(*by_id("words"));
    words->data = "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d";
    words->mark_style_data();
    Step const turned = update_and_check(*document, set, kept);
    CHECK_EQ(turned.difference.value_or(""), std::string());

    // A list item's class changes nothing it counts: kept to itself.
    toggle_class(*by_id("two"), "pick");
    Step const picked = update_and_check(*document, set, kept);
    CHECK(!picked.outcome.whole);
    CHECK_EQ(picked.difference.value_or(""), std::string());

    // A new list item numbers the ones after it: the counters are walked
    // again over the kept styles, nothing else is computed, and every item
    // after it has its new number (the check against a whole restyle).
    dom::Element* three = make(*document, "li", "");
    by_id("list")->insert_before(*three, by_id("one"));
    Step const numbered = update_and_check(*document, set, kept);
    CHECK(!numbered.outcome.whole);
    CHECK(numbered.outcome.layout);
    CHECK(numbered.outcome.computed < std::size_t(10));
    CHECK_EQ(numbered.difference.value_or(""), std::string());
    // And one taken out, the same.
    three->remove();
    Step const unnumbered = update_and_check(*document, set, kept);
    CHECK(!unnumbered.outcome.whole);
    CHECK_EQ(unnumbered.difference.value_or(""), std::string());

    // A sibling combinator reaches the siblings after the change.
    toggle_class(*by_id("s1"), "leaf");
    Step const sibling = update_and_check(*document, set, kept);
    CHECK(!sibling.outcome.whole);
    CHECK_EQ(sibling.outcome.computed, std::size_t(3));
    CHECK_EQ(sibling.difference.value_or(""), std::string());

    // Body's overflow goes to the viewport: body and root settled again.
    toggle_class(*find_body(*document), "scroll");
    Step const scrolled = update_and_check(*document, set, kept);
    CHECK(!scrolled.outcome.whole);
    CHECK_EQ(scrolled.difference.value_or(""), std::string());

    // A removed element keeps no style.
    by_id("holder")->remove();
    Step const removed = update_and_check(*document, set, kept);
    CHECK(!removed.outcome.whole);
    CHECK_EQ(removed.difference.value_or(""), std::string());

    // A :has() on the subject with descendants in its argument is turned
    // only by a change inside the element: the changed element and its
    // ancestors are computed again, and nothing else.
    css::StyleSet with_has(std::vector<css::SheetSource> { { "div:has(.on) { color: red }", std::nullopt } });
    Kept has_kept;
    update_and_check(*document, with_has, has_kept);
    toggle_class(*by_id("s2"), "on");
    Step const has = update_and_check(*document, with_has, has_kept);
    CHECK(!has.outcome.whole);
    CHECK_EQ(has.difference.value_or(""), std::string());
    std::size_t ancestors = 0;
    for (dom::Node const* up = by_id("s2"); up && up->is_element(); up = up->parent())
        ++ancestors;
    CHECK(has.outcome.computed < count_elements(*document));
    CHECK(has.outcome.computed >= ancestors);
    toggle_class(*by_id("s2"), "on");
    Step const has_back = update_and_check(*document, with_has, has_kept);
    CHECK(!has_back.outcome.whole);
    CHECK_EQ(has_back.difference.value_or(""), std::string());
    // On an anchor above the subject that its own selectors name: the
    // anchor with the change inside it is computed again, and what it holds.
    css::StyleSet anchored(std::vector<css::SheetSource> { { "div:has(.on) span { color: red }", std::nullopt } });
    Kept anchored_kept;
    update_and_check(*document, anchored, anchored_kept);
    toggle_class(*by_id("s2"), "on");
    Step const anchored_step = update_and_check(*document, anchored, anchored_kept);
    CHECK(!anchored_step.outcome.whole);
    CHECK_EQ(anchored_step.difference.value_or(""), std::string());
    toggle_class(*by_id("s2"), "on");
    Step const anchored_back = update_and_check(*document, anchored, anchored_kept);
    CHECK(!anchored_back.outcome.whole);
    CHECK_EQ(anchored_back.difference.value_or(""), std::string());
    // The same through :not() or :is(): a :has() on the subject of their
    // argument is tested on the anchor too.
    for (std::string_view const sheet : { "div:not(:has(.on)) span { color: red }", "div:is(.x, :has(> .on)) span { color: red }" }) {
        css::StyleSet through(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
        Kept through_kept;
        update_and_check(*document, through, through_kept);
        toggle_class(*by_id("s2"), "on");
        Step const through_step = update_and_check(*document, through, through_kept);
        CHECK(!through_step.outcome.whole);
        CHECK_EQ(through_step.difference.value_or(""), std::string());
        toggle_class(*by_id("s2"), "on");
        Step const through_back = update_and_check(*document, through, through_kept);
        CHECK(!through_back.outcome.whole);
        CHECK_EQ(through_back.difference.value_or(""), std::string());
    }
    // Starting beside the element: the elements before the change among
    // its siblings, and before each of its ancestors, are computed again,
    // and not the whole document. So with an anchor left by + or ~, and
    // one inside an :is() or :where() that a descendant or child follows.
    for (std::string_view const sheet : { "div:has(+ .on) { color: red }", "div:has(~ p .on) { color: red }",
             "div:has(+ div .on) span { color: red }", "div:has(.on) + p { color: red }",
             "div:not(:has(.on)) + p { color: red }", "div:has(> .on) ~ p b { color: red }",
             ":is(div:has(.on) span) { color: red }", ":where(div:has(.on) > p) b { color: red }" }) {
        css::StyleSet beside(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
        Kept beside_kept;
        update_and_check(*document, beside, beside_kept);
        toggle_class(*by_id("s2"), "on");
        Step const beside_step = update_and_check(*document, beside, beside_kept);
        CHECK(!beside_step.outcome.whole);
        CHECK(beside_step.outcome.computed < count_elements(*document));
        CHECK_EQ(beside_step.difference.value_or(""), std::string());
        toggle_class(*by_id("s2"), "on");
        Step const beside_back = update_and_check(*document, beside, beside_kept);
        CHECK(!beside_back.outcome.whole);
        CHECK_EQ(beside_back.difference.value_or(""), std::string());
    }
    // An anchor that is any element below one that is named: the named one
    // anchors it, since what the :has() is tested on is inside it. And
    // anchors past any count, filed by id, class and name: a page that
    // writes one per component keeps every one, and each still turns.
    std::string many;
    for (int i = 0; i < 300; ++i)
        many += ".c" + std::to_string(i) + ":not(:has(.x" + std::to_string(i) + ")) span { color: red }\n";
    many += "#sib:has(.on) .tail { color: blue }\n.leaf:has(~ .on) { margin-left: 1px }\n"
            "body div:has(> .on) b { font-weight: 700 }\n";
    for (std::string const& sheet : { std::string("div :has(.on) b { color: red }"),
             std::string("#sib > :has(+ .on) ~ b { color: red }"), std::string("body :not(:has(.on)) span { color: red }"),
             many }) {
        css::StyleSet named_above(std::vector<css::SheetSource> { { sheet, std::nullopt } });
        Kept named_kept;
        update_and_check(*document, named_above, named_kept);
        toggle_class(*by_id("s2"), "on");
        Step const named_step = update_and_check(*document, named_above, named_kept);
        CHECK(!named_step.outcome.whole);
        CHECK(named_step.outcome.computed < count_elements(*document));
        CHECK_EQ(named_step.difference.value_or(""), std::string());
        toggle_class(*by_id("s2"), "on");
        Step const named_back = update_and_check(*document, named_above, named_kept);
        CHECK(!named_back.outcome.whole);
        CHECK_EQ(named_back.difference.value_or(""), std::string());
    }
    // An anchor that is any element, or a :has() inside another selector's
    // argument: the update need not be whole (an ancestor's subtree is
    // computed again only where its :has() answer turned), and it must come
    // out as a whole one would.
    for (std::string_view const sheet : { ":has(.on) p { color: red }", ":not(div:has(.on)) > p { color: red }",
             ":not(:has(.on)) span { color: red }", "div:not(:has(.on) b) span { color: red }" }) {
        css::StyleSet wide(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
        Kept wide_kept;
        update_and_check(*document, wide, wide_kept);
        toggle_class(*by_id("s2"), "on");
        Step const reached = update_and_check(*document, wide, wide_kept);
        CHECK_EQ(reached.difference.value_or(""), std::string());
        toggle_class(*by_id("s2"), "on");
        Step const back = update_and_check(*document, wide, wide_kept);
        CHECK_EQ(back.difference.value_or(""), std::string());
    }
}

// A ::first-letter style handed down a chain of first block children,
// moved by changes the chain's own elements are not computed again for:
// the block stops asking, a box in the chain leaves the flow, one becomes
// a flex container. Each update is local and leaves what a whole one does.
void first_letters_handed_down()
{
    auto document = html::parse_document(std::string_view(R"(<!doctype html><html><head></head><body>
<div id=asker class=ask><div id=mid><div id=deep>first</div></div><div id=next>then</div></div>
</body></html>)"));
    auto by_id = [&](std::string_view id) -> dom::Element* {
        std::vector<dom::Node*> pending { document.get() };
        while (!pending.empty()) {
            dom::Node* node = pending.back();
            pending.pop_back();
            if (node->is_element()) {
                dom::Attr const* attribute = static_cast<dom::Element*>(node)->find_attribute("id");
                if (attribute && attribute->value == id)
                    return static_cast<dom::Element*>(node);
            }
            for (dom::Node* child : node->children())
                pending.push_back(child);
        }
        return nullptr;
    };
    css::StyleSet const set(std::vector<css::SheetSource> { { std::string(R"(
.ask::first-letter { color: rgb(200, 0, 0) }
.gone { display: none }
.out { float: left }
.flex { display: flex }
)"), std::nullopt } });
    Kept kept;
    Step const first = update_and_check(*document, set, kept);
    CHECK(first.outcome.whole);
    std::pair<std::string_view, std::string_view> const steps[] = {
        { "asker", "ask" }, { "asker", "ask" }, { "mid", "gone" }, { "mid", "gone" },
        { "mid", "out" }, { "mid", "out" }, { "mid", "flex" }, { "mid", "flex" },
    };
    for (auto const& [id, name] : steps) {
        dom::Element* const element = by_id(id);
        CHECK(element);
        if (!element)
            return;
        toggle_class(*element, name);
        Step const step = update_and_check(*document, set, kept);
        CHECK(!step.outcome.whole);
        CHECK_EQ(step.difference.value_or(""), std::string());
    }
}

// The focus moved from an element to one that holds it: the holder was in
// the old chain already (:focus-within) and is the focused one now, which
// its own :focus and :focus-visible rules read.
void focus_moves_up()
{
    Page page = make_page(200);
    css::StyleSet const set(std::vector<css::SheetSource> { { std::string(state_sheet), std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    dom::Element* group = nullptr;
    dom::Element* leaf = nullptr;
    for (dom::Element* element : page.elements) {
        dom::Attr const* const classes = element->find_attribute("class");
        if (!group && classes && classes->value.find("group") != std::string::npos)
            group = element;
        if (group && !leaf && classes && classes->value == "leaf" && element->parent() && element->parent()->parent() == group)
            leaf = element;
    }
    CHECK(group != nullptr && leaf != nullptr);
    page.document->set_focused(leaf, true);
    Step const inside = update_and_check(*page.document, set, kept);
    CHECK_EQ(inside.difference.value_or(""), std::string());
    CHECK_EQ(kept.styles.at(group).padding_top.value, 0.0f); // not focused itself
    page.document->set_focused(group, true);
    Step const moved = update_and_check(*page.document, set, kept);
    CHECK_EQ(moved.difference.value_or(""), std::string());
    CHECK_EQ(kept.styles.at(group).padding_top.value, 4.0f); // .group:focus-visible
}

// --- Shadow trees ------------------------------------------------------------
//
// The same instrument over a page of components: hosts with a shadow tree
// each — a style element, slots by name and a default one, a nested host
// that hands a slot on — their own children slotted, unslotted and moved
// between slots, and a document sheet that styles hosts and their parts.
// What changes: the classes of hosts, of what is inside the trees and of
// what is slotted, the slot a child asks for, a slot's name, a tree's sheet,
// the children of hosts and of trees, new shadow roots on plain elements.

constexpr std::string_view shadow_page_sheet = R"(
body { color: rgb(10, 20, 30); font-size: 15px }
.card { margin: 1px }
x-card { color: rgb(7, 8, 9) }
.card.on { border: 1px solid rgb(1, 2, 3) }
p { color: rgb(200, 0, 0) }
.inner { background-color: rgb(250, 0, 250) }
.pick { font-weight: bold }
.dark .lit { text-indent: 2px }
x-card::part(head) { letter-spacing: 2px }
.card.on::part(head) { word-spacing: 1px }
.lit + .lit { margin-left: 2px }
)";

constexpr std::string_view shadow_tree_sheet = R"(
:host { display: block; padding: 2px; color: rgb(0, 0, 100) }
:host(.on) { padding: 5px }
:host(.on) .inner { font-style: italic }
:host-context(.dark) .inner { color: rgb(9, 9, 9) }
.inner { margin-left: 1px }
.inner.pick { margin-left: 4px }
p { color: rgb(0, 120, 0) }
::slotted(.lit) { text-decoration: underline }
::slotted(p) { margin-top: 3px }
:host(.on) ::slotted(.pick) { letter-spacing: 1px }
slot[name=head]::slotted(*) { font-size: 20px }
.inner:first-child { padding-top: 1px }
:host(:empty) .inner { text-indent: 2px }
)";

constexpr std::string_view shadow_tree_sheet_other = R"(
:host { display: block; padding: 3px }
.inner { margin-left: 7px; color: rgb(50, 60, 70) }
::slotted(*) { margin-bottom: 2px }
)";

std::size_t count_shadow_including(dom::Node& node)
{
    std::size_t count = 0;
    dom::for_each_shadow_including(node, [&count](dom::Node& inside) { count += inside.is_element() ? 1 : 0; });
    return count;
}

struct ShadowPage {
    std::unique_ptr<dom::Document> document;
    dom::Element* body = nullptr;
    dom::Element* wrapper = nullptr;
    std::vector<dom::Element*> elements; // every element made, light or in a shadow tree
    std::vector<dom::Text*> sheets; // the text of each tree's style element
};

dom::Element* note(ShadowPage& page, dom::Element* element)
{
    page.elements.push_back(element);
    return element;
}

// A shadow tree on `host`: a sheet, a named slot inside a part, a paragraph
// of its own, and the default slot — in a nested host now and then, whose
// own tree hands the slot on.
void give_shadow_tree(ShadowPage& page, dom::Element& host, bool nested)
{
    dom::Document& document = *page.document;
    dom::ShadowRoot& shadow = host.attach_shadow();
    dom::Element* style = note(page, make(document, "style", ""));
    dom::Text* sheet = make_text(document, shadow_tree_sheet);
    page.sheets.push_back(sheet);
    style->append_child(*sheet);
    shadow.append_child(*style);
    dom::Element* head = note(page, make(document, "div", "inner"));
    head->attributes().push_back(dom::Attr { "part", "head", "", "" });
    dom::Element* head_slot = note(page, make(document, "slot", ""));
    head_slot->attributes().push_back(dom::Attr { "name", "head", "", "" });
    head_slot->append_child(*make_text(document, "no head"));
    head->append_child(*head_slot);
    shadow.append_child(*head);
    dom::Element* own = note(page, make(document, "p", "inner"));
    own->append_child(*make_text(document, "shadow text"));
    shadow.append_child(*own);
    dom::Element* rest = note(page, make(document, "div", "inner"));
    dom::Element* rest_slot = note(page, make(document, "slot", ""));
    if (nested) {
        dom::Element* inner_host = note(page, make(document, "x-card", "card"));
        inner_host->append_child(*rest_slot);
        rest->append_child(*inner_host);
        give_shadow_tree(page, *inner_host, false);
    } else {
        rest->append_child(*rest_slot);
    }
    shadow.append_child(*rest);
}

dom::Element* make_light_child(ShadowPage& page, Sequence& random)
{
    dom::Document& document = *page.document;
    std::size_t const pick = random.below(5);
    dom::Element* child = note(page, make(document, pick == 1 ? "p" : pick == 4 ? "b" : "span", pick == 0 || pick == 2 ? "lit" : ""));
    if (pick == 0)
        child->attributes().push_back(dom::Attr { "slot", "head", "", "" });
    if (pick == 4)
        child->attributes().push_back(dom::Attr { "slot", "nowhere", "", "" });
    child->append_child(*make_text(document, "light"));
    return child;
}

dom::Element* make_host(ShadowPage& page, Sequence& random, int index)
{
    dom::Element* host = note(page, make(*page.document, index % 2 == 0 ? "x-card" : "div", "card"));
    give_shadow_tree(page, *host, index % 5 == 2);
    int const children = 1 + static_cast<int>(random.below(4));
    for (int i = 0; i < children; ++i)
        host->append_child(*make_light_child(page, random));
    return host;
}

void shadow_trees(std::uint64_t seed)
{
    ShadowPage page;
    page.document = html::parse_document(std::string_view("<!doctype html><html><head></head><body></body></html>"));
    page.body = find_body(*page.document);
    page.wrapper = note(page, make(*page.document, "section", ""));
    page.body->append_child(*page.wrapper);
    Sequence random { seed };
    for (int index = 0; index < 60; ++index)
        page.wrapper->append_child(*make_host(page, random, index));
    css::StyleSet const set(std::vector<css::SheetSource> { { std::string(shadow_page_sheet), std::nullopt } });
    Kept shell;
    Kept script;
    Step const first = update_and_check(*page.document, set, shell);
    CHECK(first.outcome.whole);
    CHECK_EQ(first.difference.value_or(""), std::string());

    // What the rules say, read off one host: the tree's own rules inside
    // it and nowhere else, the document's on the host and on what is
    // slotted, and each across the boundary where a selector says so.
    {
        dom::Element* host = nullptr;
        for (dom::Element* element : page.elements) {
            if (element->shadow_root() != nullptr && element->parent() == page.wrapper && element->local_name() == "x-card") {
                host = element;
                break;
            }
        }
        CHECK(host != nullptr);
        dom::Element* inner_paragraph = nullptr;
        dom::Element* part = nullptr;
        for (dom::Node* child : host->shadow_root()->children()) {
            if (!child->is_element())
                continue;
            auto* element = static_cast<dom::Element*>(child);
            if (element->is_html("p"))
                inner_paragraph = element;
            if (element->has_attribute("part"))
                part = element;
        }
        CHECK(inner_paragraph != nullptr && part != nullptr);
        css::ComputedStyle const& host_style = shell.styles.at(host);
        CHECK_EQ(host_style.display, css::Display::Block); // :host
        CHECK_EQ(host_style.padding_top.value, 2.0f); // :host
        CHECK_EQ(host_style.margin_top.value, 1.0f); // the document's .card
        // The document's rule for the host wins over the tree's :host, which
        // is the more specific of the two: the outer tree first (css-cascade-5 §6.1).
        CHECK_EQ(host_style.color.r, 7);
        CHECK_EQ(host_style.color.b, 9);
        css::ComputedStyle const& paragraph_style = shell.styles.at(inner_paragraph);
        CHECK_EQ(paragraph_style.color.g, 120); // the tree's p, not the document's
        CHECK_EQ(paragraph_style.color.r, 0);
        CHECK_EQ(paragraph_style.background_color.a, 0); // the document's .inner does not reach in
        CHECK_EQ(shell.styles.at(part).letter_spacing, 2.0f); // x-card::part(head)
        dom::Element* slotted_paragraph = make(*page.document, "p", "");
        page.elements.push_back(slotted_paragraph);
        host->append_child(*slotted_paragraph);
        Step const added = update_and_check(*page.document, set, shell);
        CHECK_EQ(added.difference.value_or(""), std::string());
        css::ComputedStyle const& slotted_style = shell.styles.at(slotted_paragraph);
        CHECK_EQ(slotted_style.color.r, 200); // the document's p wins over what it inherits
        CHECK_EQ(slotted_style.margin_top.value, 3.0f); // ::slotted(p)
        // A child no slot takes is not styled at all.
        dom::Element* stray = make(*page.document, "i", "");
        stray->attributes().push_back(dom::Attr { "slot", "nowhere", "", "" });
        page.elements.push_back(stray);
        host->append_child(*stray);
        Step const strayed = update_and_check(*page.document, set, shell);
        CHECK_EQ(strayed.difference.value_or(""), std::string());
        CHECK(!shell.styles.contains(stray));
        // Until it asks for a slot that is there.
        remove_attribute(*stray, "slot");
        dom::slot_attribute_changed(*stray);
        Step const taken = update_and_check(*page.document, set, shell);
        CHECK_EQ(taken.difference.value_or(""), std::string());
        CHECK(shell.styles.contains(stray));
        // The host's class reaches the tree through :host().
        toggle_class(*host, "on");
        Step const turned = update_and_check(*page.document, set, shell);
        CHECK_EQ(turned.difference.value_or(""), std::string());
        CHECK(!turned.outcome.whole);
        CHECK_EQ(shell.styles.at(host).padding_top.value, 5.0f);
        CHECK(shell.styles.at(inner_paragraph).font_style != css::FontStyle::Normal);
        CHECK_EQ(shell.styles.at(part).word_spacing, 1.0f); // .card.on::part(head)
        CHECK(turned.outcome.computed < 40);
    }

    std::size_t differences = 0;
    std::size_t computed_total = 0;
    std::size_t whole_updates = 0;
    std::string whole_reasons;
    std::string first_difference;
    int const steps = 400;
    for (int step = 0; step < steps; ++step) {
        std::vector<dom::Element*> live;
        std::vector<dom::Element*> hosts;
        std::vector<dom::Element*> slots;
        for (dom::Element* element : page.elements) {
            if (!element->is_connected())
                continue;
            live.push_back(element);
            if (element->shadow_root() != nullptr)
                hosts.push_back(element);
            if (element->is_slot())
                slots.push_back(element);
        }
        dom::Element& target = *live[random.below(live.size())];
        bool const movable = &target != page.wrapper;
        std::size_t const mutation = random.below(11);
        std::string const about = "mutation " + std::to_string(mutation) + " on <" + target.local_name() + ">"
            + (target.shadow_root() != nullptr ? " (a host)" : "") + (target.root().is_shadow_root() ? " in a shadow tree" : "")
            + (target.assigned_slot() != nullptr ? " (slotted)" : "");
        switch (mutation) {
        case 0:
            toggle_class(target, "on");
            break;
        case 1:
            toggle_class(target, random.below(2) ? "pick" : "lit");
            break;
        case 2:
            toggle_class(random.below(3) ? *page.wrapper : target, "dark");
            break;
        case 3: {
            std::size_t const pick = random.below(3);
            if (pick == 0)
                remove_attribute(target, "slot");
            else
                set_attribute(target, "slot", pick == 1 ? "head" : "nowhere");
            dom::slot_attribute_changed(target);
            break;
        }
        case 4:
            if (!hosts.empty() && random.below(3) != 0) {
                dom::Element& host = *hosts[random.below(hosts.size())];
                host.insert_before(*make_light_child(page, random),
                    host.children().empty() ? nullptr : host.children()[random.below(host.children().size())]);
            } else if (!hosts.empty()) {
                dom::Element* inner = note(page, make(*page.document, "p", "inner"));
                inner->append_child(*make_text(*page.document, "more"));
                hosts[random.below(hosts.size())]->shadow_root()->append_child(*inner);
            }
            break;
        case 5:
            if (movable)
                target.remove();
            break;
        case 6:
            if (!slots.empty()) {
                dom::Element& slot = *slots[random.below(slots.size())];
                std::size_t const pick = random.below(3);
                if (pick == 0)
                    remove_attribute(slot, "name");
                else
                    set_attribute(slot, "name", pick == 1 ? "head" : "other");
                dom::slot_name_changed(slot);
            }
            break;
        case 7:
            if (!page.sheets.empty()) {
                dom::Text& sheet = *page.sheets[random.below(page.sheets.size())];
                sheet.data = std::string(sheet.data == shadow_tree_sheet ? shadow_tree_sheet_other : shadow_tree_sheet);
                sheet.mark_style_data();
            }
            break;
        case 8: {
            std::size_t const pick = random.below(3);
            if (pick == 0)
                page.document->set_hovered(&target);
            else if (pick == 1)
                page.document->set_focused(random.below(4) ? &target : nullptr, true);
            else
                page.document->set_active(random.below(2) ? &target : nullptr);
            break;
        }
        case 9:
            if (target.shadow_root() == nullptr && target.is_html() && dom::is_valid_shadow_host_name(target.local_name()))
                give_shadow_tree(page, target, false);
            else
                page.wrapper->append_child(*make_host(page, random, step));
            break;
        case 10:
            // Moved elsewhere, never into itself — through a shadow root either.
            if (movable && live.size() > 1) {
                dom::Element* to = live[random.below(live.size())];
                bool inside = false;
                for (dom::Node const* up = to; up; up = up->parent_or_host())
                    inside = inside || up == &target;
                if (!inside && !to->is_html("style"))
                    to->append_child(target);
            }
            break;
        }
        Step const result = update_and_check(*page.document, set, shell);
        computed_total += result.outcome.computed;
        whole_updates += result.outcome.whole ? 1 : 0;
        if (result.outcome.whole)
            whole_reasons += std::string(whole_reasons.empty() ? "" : "; ") + std::string(result.outcome.reason);
        if (result.difference) {
            ++differences;
            if (first_difference.empty())
                first_difference = "seed " + std::to_string(seed) + " step " + std::to_string(step) + " (" + about + "): " + *result.difference;
        }
        if (step % 7 == 3) {
            Step const other = update_and_check(*page.document, set, script);
            if (other.difference) {
                ++differences;
                if (first_difference.empty())
                    first_difference = "seed " + std::to_string(seed) + " step " + std::to_string(step) + " (second holder, " + about + "): " + *other.difference;
            }
        }
    }
    CHECK_EQ(first_difference, std::string());
    CHECK_EQ(differences, std::size_t(0));
    std::size_t const final_size = count_shadow_including(*page.document);
    std::cout << "  shadow trees: " << steps << " mutations over " << final_size << " elements: " << computed_total
              << " computed in all, " << whole_updates << " whole (" << whole_reasons << ")\n";
    CHECK(computed_total < static_cast<std::size_t>(steps) * final_size / 3);
}

}

// `:nth-child(An+B of S)`: a sibling whose own state changed may move the
// others' places among what S matches, so they are computed again. The root
// has no element siblings: a change of its own is its own, as in a sheet
// without `of S` (cnn.com toggles classes on <html> and has an `of S` rule,
// and every toggle computed the whole page again).
void nth_of_at_the_root()
{
    Page page = make_page(3000);
    std::string const sheet = std::string(page_sheet) + ".row:nth-child(2 of .on) { margin-top: 4px }\n";
    css::StyleSet set(std::vector<css::SheetSource> { { sheet, std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);

    dom::Element& html = static_cast<dom::Element&>(*page.body->parent());
    toggle_class(html, "wide");
    Step const root = update_and_check(*page.document, set, kept);
    CHECK(!root.outcome.whole);
    CHECK_EQ(root.outcome.computed, std::size_t(2)); // the root, and the body `html.wide body` names
    CHECK_EQ(root.difference.value_or(""), std::string());

    // Among siblings it still reaches the others: a row's class, checked
    // against a from-scratch resolution.
    dom::Element* row = nullptr;
    for (dom::Element* element : page.elements) {
        dom::Attr const* classes = element->find_attribute("class");
        if (classes && (" " + classes->value + " ").find(" row ") != std::string::npos && element->previous_sibling()) {
            row = element;
            break;
        }
    }
    CHECK(row != nullptr);
    toggle_class(*row, "on");
    Step const sibling = update_and_check(*page.document, set, kept);
    CHECK(!sibling.outcome.whole);
    CHECK(sibling.outcome.computed > 1);
    CHECK_EQ(sibling.difference.value_or(""), std::string());
}

// A change inside a :has() anchor reaches the subjects of the selectors it
// anchors, not everything the anchor holds (cnn.com's header and content
// wrappers are anchors; every insertion under them computed thousands).
void anchor_reaches_its_subjects()
{
    Page page = make_page(3000);
    css::StyleSet set(std::vector<css::SheetSource> { { ".group:has(.on) .leaf { font-style: italic }", std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);

    auto const has_class = [](dom::Element const& element, std::string_view name) {
        dom::Attr const* classes = element.find_attribute("class");
        return classes && (" " + classes->value + " ").find(" " + std::string(name) + " ") != std::string::npos;
    };
    dom::Element* leaf = nullptr;
    dom::Element* group = nullptr;
    for (dom::Element* element : page.elements) {
        if (!element->is_connected() || !has_class(*element, "leaf"))
            continue;
        for (dom::Node* up = element->parent(); up; up = up->parent()) {
            if (up->is_element() && has_class(static_cast<dom::Element&>(*up), "group")) {
                group = static_cast<dom::Element*>(up);
                break;
            }
        }
        if (group) {
            leaf = element;
            break;
        }
    }
    CHECK(leaf != nullptr && group != nullptr);
    if (!leaf || !group)
        return;
    std::size_t ancestors = 0;
    for (dom::Node* up = leaf->parent(); up; up = up->parent())
        ancestors += up->is_element() ? 1 : 0;
    std::size_t held = 0;
    std::size_t leaves = 0;
    std::vector<dom::Node const*> pending { group };
    while (!pending.empty()) {
        dom::Node const* node = pending.back();
        pending.pop_back();
        if (node->is_element()) {
            ++held;
            leaves += has_class(static_cast<dom::Element const&>(*node), "leaf") ? 1 : 0;
        }
        for (dom::Node const* child : node->children())
            pending.push_back(child);
    }
    toggle_class(*leaf, "on");
    Step const step = update_and_check(*page.document, set, kept);
    CHECK(!step.outcome.whole);
    CHECK_EQ(step.difference.value_or(""), std::string());
    CHECK(step.outcome.computed <= 1 + ancestors + leaves);
    CHECK(step.outcome.computed < held + ancestors); // not the anchor's whole subtree
}

// A child arriving among a group's children: the sheet reads places above
// the subject only on a frame, so the rows are computed again themselves,
// not with everything in them.
void places_reach_by_feature()
{
    Page page = make_page(3000);
    css::StyleSet set(std::vector<css::SheetSource> { { ".frame:first-child .inner { margin-top: 2px }\n"
                                                         ".leaf + .leaf { margin-left: 1px }\n",
        std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    dom::Element* group = nullptr;
    for (dom::Node* child : page.body->children()) {
        if (!child->is_element())
            continue;
        for (dom::Node const* inside : child->children()) {
            if (inside->is_element() && static_cast<dom::Element const&>(*inside).find_attribute("class")
                && static_cast<dom::Element const&>(*inside).find_attribute("class")->value == "frame")
                group = static_cast<dom::Element*>(child);
        }
        if (group)
            break;
    }
    CHECK(group != nullptr);
    if (!group)
        return;
    std::size_t children = 0;
    for (dom::Node const* child : group->children())
        children += child->is_element() ? 1 : 0;
    std::size_t const held = count_elements(*group);
    dom::Element* arrival = make(*page.document, "p", "");
    page.elements.push_back(arrival);
    group->insert_before(*arrival, group->children().front());
    Step const step = update_and_check(*page.document, set, kept);
    CHECK(!step.outcome.whole);
    CHECK_EQ(step.difference.value_or(""), std::string());
    // The new child, each sibling, and what the frame holds.
    CHECK(step.outcome.computed <= 1 + children + 1);
    CHECK(step.outcome.computed * 2 < held);
}

// A child arriving where the sheet reads :empty only on the subject: the
// element that holds it is computed again itself, not with all it holds.
void emptiness_is_the_holders()
{
    Page page = make_page(3000);
    css::StyleSet set(std::vector<css::SheetSource> { { ".e:empty { background-color: rgb(1, 1, 1) }\n"
                                                         ".row:not(:empty) { margin-top: 1px }\n",
        std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    dom::Element* group = nullptr;
    for (dom::Node* child : page.body->children()) {
        if (child->is_element()) {
            group = static_cast<dom::Element*>(child);
            break;
        }
    }
    CHECK(group != nullptr);
    if (!group)
        return;
    std::size_t children = 0;
    for (dom::Node const* child : group->children())
        children += child->is_element() ? 1 : 0;
    std::size_t const held = count_elements(*group);
    dom::Element* arrival = make(*page.document, "p", "");
    page.elements.push_back(arrival);
    group->append_child(*arrival);
    Step const step = update_and_check(*page.document, set, kept);
    CHECK(!step.outcome.whole);
    CHECK_EQ(step.difference.value_or(""), std::string());
    // The group, each of its children, and the new one.
    CHECK(step.outcome.computed <= 1 + children + 1);
    CHECK(step.outcome.computed * 2 < held);
}

// The first element child of the first child of the body that holds one
// with the class: a group of rows to change.
dom::Element* group_holding(Page& page, std::string_view classes)
{
    for (dom::Node* child : page.body->children()) {
        if (!child->is_element())
            continue;
        for (dom::Node const* inside : child->children()) {
            if (inside->is_element() && static_cast<dom::Element const&>(*inside).find_attribute("class")
                && static_cast<dom::Element const&>(*inside).find_attribute("class")->value == classes)
                return static_cast<dom::Element*>(child);
        }
    }
    return nullptr;
}

// A row arriving among others where only :has() arguments read siblings
// and places: the rows before it are asked again (their :has(+ ...) may
// have turned), each itself, and nothing inside the others.
void has_sibling_reads_stay_with_the_anchors()
{
    Page page = make_page(3000);
    css::StyleSet set(std::vector<css::SheetSource> { { ".row:has(+ .row.on) { color: rgb(200, 0, 0) }\n"
                                                         ".row:has(> .leaf:first-child.pick) { margin-top: 2px }\n"
                                                         ".leaf:has(~ .tail.pick) { padding-left: 6px }\n"
                                                         ".leaf { color: inherit }\n",
        std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    dom::Element* group = group_holding(page, "row");
    CHECK(group != nullptr);
    if (!group)
        return;
    std::size_t children = 0;
    for (dom::Node const* child : group->children())
        children += child->is_element() ? 1 : 0;
    std::size_t const held = count_elements(*group);
    dom::Element* arrival = make(*page.document, "div", "row on");
    dom::Element* leaf = make(*page.document, "span", "leaf pick");
    arrival->append_child(*leaf);
    page.elements.push_back(arrival);
    page.elements.push_back(leaf);
    dom::Node* second = nullptr;
    for (dom::Node* child : group->children()) {
        if (child->is_element() && !second && child != group->children().front())
            second = child;
    }
    group->insert_before(*arrival, second);
    Step const step = update_and_check(*page.document, set, kept);
    CHECK(!step.outcome.whole);
    CHECK_EQ(step.difference.value_or(""), std::string());
    // The row before it turned red, and what inherits its color with it.
    std::size_t turned = 0;
    for (dom::Node* child : group->children()) {
        if (child->is_element()) {
            CHECK_EQ(kept.styles.at(static_cast<dom::Element*>(child)).color.r, 200);
            turned = count_elements(*child);
            break;
        }
    }
    // Each row, the two that arrived, what inherits from the row that
    // turned, and the ancestors asked whether a :has() of theirs turned.
    CHECK(step.outcome.computed <= children + 2 + turned + 4);
    CHECK(step.outcome.computed * 2 < held);

    // It leaves again: the row before it turns back.
    arrival->remove();
    Step const left = update_and_check(*page.document, set, kept);
    CHECK(!left.outcome.whole);
    CHECK_EQ(left.difference.value_or(""), std::string());
    CHECK(left.outcome.computed * 2 < held);

    // A leaf taken out from the front of a row: its :first-child turns.
    dom::Element* row = static_cast<dom::Element*>(second);
    dom::Element* first_leaf = nullptr;
    for (dom::Node* child : row->children()) {
        if (child->is_element()) {
            first_leaf = static_cast<dom::Element*>(child);
            break;
        }
    }
    CHECK(first_leaf != nullptr);
    if (!first_leaf)
        return;
    toggle_class(*first_leaf, "pick");
    Step const picked = update_and_check(*page.document, set, kept);
    CHECK_EQ(picked.difference.value_or(""), std::string());
    first_leaf->remove();
    Step const removed = update_and_check(*page.document, set, kept);
    CHECK(!removed.outcome.whole);
    CHECK_EQ(removed.difference.value_or(""), std::string());
}

// A long list of rows, and paragraphs among them, at the end of the body.
dom::Element* add_list(Page& page, std::size_t rows)
{
    dom::Element* list = make(*page.document, "div", "list");
    page.elements.push_back(list);
    for (std::size_t i = 0; i < rows; ++i) {
        dom::Element* row = make(*page.document, i % 5 == 2 ? "p" : "div", "row");
        row->append_child(*make_text(*page.document, "row"));
        page.elements.push_back(row);
        list->append_child(*row);
    }
    page.body->append_child(*list);
    return list;
}

dom::Node* element_child(dom::Node& parent, std::size_t index)
{
    for (dom::Node* child : parent.children()) {
        if (child->is_element() && index-- == 0)
            return child;
    }
    return nullptr;
}

// A child coming or going moves the places of the children beside where it
// came or went, and as far on from there as the selectors read: a list's
// first and last rows, the row after a new one, all after it where places
// are counted from the front, all before it where they are counted from the
// back. Text coming or going moves none.
void places_move_from_where_a_child_came()
{
    struct Case {
        std::string_view sheet;
        bool from_front;
        bool from_back;
    };
    Case const cases[] = {
        { ".row:first-child { margin-top: 2px }\n.row:last-child { margin-bottom: 2px }\n.row + .row { padding-top: 1px }\n"
          ".row:only-child { padding-left: 2px }\n",
            false, false },
        { ".row:nth-child(odd) { margin-top: 2px }\np:first-of-type { padding-top: 3px }\n", true, false },
        { ".row:nth-last-child(3n) { margin-top: 2px }\np:last-of-type { padding-top: 3px }\n", false, true },
        { ".row + .row + .row { margin-top: 2px }\n.list > :first-child .x { color: rgb(1, 2, 3) }\n", false, false },
        { ".row ~ p { margin-top: 2px }\n", true, false },
    };
    for (Case const& test : cases) {
        Page page = make_page(1000);
        std::size_t const rows = 300;
        dom::Element* list = add_list(page, rows);
        css::StyleSet set(std::vector<css::SheetSource> { { std::string(test.sheet), std::nullopt } });
        Kept kept;
        update_and_check(*page.document, set, kept);
        auto const step = [&](std::size_t most) {
            Step const done = update_and_check(*page.document, set, kept);
            CHECK(!done.outcome.whole);
            CHECK_EQ(done.difference.value_or(""), std::string());
            if (done.outcome.computed > most)
                std::cout << "  " << test.sheet.substr(0, 40) << "...: " << done.outcome.computed << " computed, at most " << most << " expected\n";
            CHECK(done.outcome.computed <= most);
        };
        std::size_t const near = 3 + 2; // the new one, those beside it, and a run of + after them
        // At the end, in the middle, at the front.
        dom::Element* last = make(*page.document, "div", "row");
        page.elements.push_back(last);
        list->append_child(*last);
        step(test.from_back ? rows + 2 : near);
        dom::Element* middle = make(*page.document, "p", "row");
        page.elements.push_back(middle);
        list->insert_before(*middle, element_child(*list, 150));
        step(test.from_front || test.from_back ? rows / 2 + near : near);
        dom::Element* first = make(*page.document, "p", "row");
        page.elements.push_back(first);
        list->insert_before(*first, list->children().front());
        step(test.from_front ? rows + 4 : near);
        // Taken out again: from the front, the middle, the end.
        first->remove();
        step(test.from_front ? rows + 4 : near);
        middle->remove();
        step(test.from_front || test.from_back ? rows / 2 + near : near);
        last->remove();
        step(test.from_back ? rows + 2 : near);
        // Two rows out of the middle, side by side, and one moved to the front.
        element_child(*list, 100)->remove();
        element_child(*list, 100)->remove();
        list->insert_before(*element_child(*list, 200), list->children().front());
        step(test.from_front || test.from_back ? rows + 4 : 3 * near);
        // Text, which has no place among the elements.
        list->append_child(*make_text(*page.document, "more"));
        list->insert_before(*make_text(*page.document, "before"), list->children().front());
        step(1);
    }
    // One left, then none.
    Page page = make_page(100);
    dom::Element* list = add_list(page, 2);
    css::StyleSet set(std::vector<css::SheetSource> { { std::string(cases[0].sheet), std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    element_child(*list, 0)->remove();
    Step const one = update_and_check(*page.document, set, kept);
    CHECK_EQ(one.difference.value_or(""), std::string());
    CHECK_EQ(kept.styles.at(static_cast<dom::Element*>(element_child(*list, 0))).padding_left.value, 2.0f);
    element_child(*list, 0)->remove();
    CHECK_EQ(update_and_check(*page.document, set, kept).difference.value_or(""), std::string());
}

// A state tested in an argument on an ancestor of the subject
// (`.tail:is(.group:hover *)`, the shape utility sheets write): a pointer
// moving from one group to another computes the groups that turned and the
// subjects inside them, not all they hold.
void argument_features_reach_the_subject()
{
    Page page = make_page(3000);
    css::StyleSet set(std::vector<css::SheetSource> { { ".tail:is(.group:hover *) { color: rgb(200, 0, 0) }\n"
                                                         ".leaf:where(.row.pick + .row *) { padding-left: 2px }\n"
                                                         ".e:not(.themed > .row > *) { margin-top: 1px }\n",
        std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    std::vector<dom::Element*> groups;
    for (dom::Node* child : page.body->children()) {
        if (child->is_element())
            groups.push_back(static_cast<dom::Element*>(child));
    }
    CHECK(groups.size() > 10);
    if (groups.size() <= 10)
        return;
    auto const leaf_in = [](dom::Element& group) {
        dom::Element* found = nullptr;
        for (dom::Node* row : group.children()) {
            for (dom::Node* inside : row->children()) {
                if (!found && inside->is_element())
                    found = static_cast<dom::Element*>(inside);
            }
        }
        return found;
    };
    page.document->set_hovered(leaf_in(*groups[3]));
    CHECK_EQ(update_and_check(*page.document, set, kept).difference.value_or(""), std::string());
    std::size_t const held = count_elements(*groups[3]) + count_elements(*groups[7]);
    page.document->set_hovered(leaf_in(*groups[7]));
    Step const moved = update_and_check(*page.document, set, kept);
    CHECK(!moved.outcome.whole);
    CHECK_EQ(moved.difference.value_or(""), std::string());
    CHECK(moved.outcome.computed * 2 < held);
    // A class on an earlier sibling of an ancestor, and on an ancestor.
    dom::Element* row = static_cast<dom::Element*>(element_child(*groups[5], 1));
    toggle_class(*row, "pick");
    Step const picked = update_and_check(*page.document, set, kept);
    CHECK_EQ(picked.difference.value_or(""), std::string());
    toggle_class(*groups[9], "themed");
    Step const themed = update_and_check(*page.document, set, kept);
    CHECK_EQ(themed.difference.value_or(""), std::string());
    CHECK(themed.outcome.computed * 2 < count_elements(*groups[9]));
}

// A change that touches nothing a :has() argument reads turns no :has():
// the element alone is computed again, not every ancestor with it. One
// that does, coming, going or changing, turns the anchors above it.
void has_needs_what_its_argument_reads()
{
    Page page = make_page(3000);
    css::StyleSet set(std::vector<css::SheetSource> { { ".group:has(.leaf.on) { color: rgb(200, 0, 0) }\n"
                                                         ".row:has(> b.pick) { margin-top: 2px }\n"
                                                         ".leaf { color: inherit }\n",
        std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    dom::Element* group = group_holding(page, "row");
    CHECK(group != nullptr);
    if (!group)
        return;
    auto* const row = static_cast<dom::Element*>(element_child(*group, 0));
    auto* const leaf = static_cast<dom::Element*>(element_child(*row, 0));
    auto const step = [&](std::size_t most) {
        Step const done = update_and_check(*page.document, set, kept);
        CHECK(!done.outcome.whole);
        CHECK_EQ(done.difference.value_or(""), std::string());
        CHECK(done.outcome.computed <= most);
    };
    // A class no argument reads, and a style attribute: the leaf alone.
    toggle_class(*leaf, "unread");
    step(1);
    set_attribute(*leaf, "style", "padding-left: 3px");
    step(1);
    // A class an argument reads: the group turns, and back.
    toggle_class(*leaf, "on");
    step(std::numeric_limits<std::size_t>::max());
    CHECK_EQ(kept.styles.at(group).color.r, 200);
    toggle_class(*leaf, "on");
    step(std::numeric_limits<std::size_t>::max());
    CHECK(kept.styles.at(group).color.r != 200);
    // An element that comes with what an argument reads, and goes.
    dom::Element* pick = make(*page.document, "b", "pick");
    page.elements.push_back(pick);
    row->append_child(*pick);
    step(std::numeric_limits<std::size_t>::max());
    CHECK_EQ(kept.styles.at(row).margin_top.value, 2.0f);
    pick->remove();
    step(std::numeric_limits<std::size_t>::max());
    CHECK_EQ(kept.styles.at(row).margin_top.value, 0.0f);
    // One that comes with nothing an argument reads: itself, and the child
    // before it, whose place the user agent's sheet may read.
    dom::Element* plain = make(*page.document, "span", "plain");
    page.elements.push_back(plain);
    row->append_child(*plain);
    step(2);
}

// A change on an ancestor reaches the elements that bear the whole of a
// subject's compound, not every one that bears the feature it is filed
// under.
void subjects_need_their_whole_compound()
{
    Page page = make_page(3000);
    css::StyleSet set(std::vector<css::SheetSource> { { ".on .leaf.pick { color: rgb(200, 0, 0) }\n"
                                                         ".on span.leaf[data-k] { margin-top: 1px }\n",
        std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    dom::Element* group = group_holding(page, "row");
    CHECK(group != nullptr);
    if (!group)
        return;
    auto* const row = static_cast<dom::Element*>(element_child(*group, 0));
    auto* const leaf = static_cast<dom::Element*>(element_child(*row, 0));
    auto* const other = static_cast<dom::Element*>(element_child(*row, 1));
    toggle_class(*leaf, "pick");
    set_attribute(*other, "data-k", "1");
    CHECK_EQ(update_and_check(*page.document, set, kept).difference.value_or(""), std::string());
    toggle_class(*group, "on");
    Step const on = update_and_check(*page.document, set, kept);
    CHECK(!on.outcome.whole);
    CHECK_EQ(on.difference.value_or(""), std::string());
    CHECK_EQ(kept.styles.at(leaf).color.r, 200);
    CHECK_EQ(kept.styles.at(other).margin_top.value, 1.0f);
    // The group, and the two leaves that bear the whole compound.
    CHECK(on.outcome.computed <= 3);
    toggle_class(*group, "on");
    Step const off = update_and_check(*page.document, set, kept);
    CHECK_EQ(off.difference.value_or(""), std::string());
    CHECK(off.outcome.computed <= 3);
}

// The element that holds the focus, the pointer or the press leaves the
// tree with what holds it: the ancestors that stay lose :focus-within,
// :hover and :active with it.
void held_states_leave_with_the_tree()
{
    Page page = make_page(1000);
    css::StyleSet set(std::vector<css::SheetSource> { { ":focus-within { background-color: rgb(1, 2, 3) }\n"
                                                         ":hover { color: rgb(4, 5, 6) }\n"
                                                         ":active { margin-top: 1px }\n",
        std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    std::vector<dom::Element*> groups;
    for (dom::Node* child : page.body->children()) {
        if (child->is_element())
            groups.push_back(static_cast<dom::Element*>(child));
    }
    CHECK(groups.size() > 4);
    if (groups.size() <= 4)
        return;
    auto const leaf_of = [](dom::Element& group) { return static_cast<dom::Element*>(element_child(*element_child(group, 0), 0)); };
    page.document->set_focused(leaf_of(*groups[1]), false);
    page.document->set_hovered(leaf_of(*groups[2]));
    page.document->set_active(leaf_of(*groups[3]));
    CHECK_EQ(update_and_check(*page.document, set, kept).difference.value_or(""), std::string());
    CHECK_EQ(kept.styles.at(page.body).background_color.b, 3);
    groups[1]->remove();
    groups[2]->remove();
    groups[3]->remove();
    Step const left = update_and_check(*page.document, set, kept);
    CHECK(!left.outcome.whole);
    CHECK_EQ(left.difference.value_or(""), std::string());
    CHECK(kept.styles.at(page.body).background_color.b != 3);
}

// One step of a sheet's case: no whole restyle, and the same styles as a
// whole resolution (the sheet named when they differ).
void step_matches(dom::Document const& document, css::StyleSet const& set, Kept& kept, std::string_view sheet, std::string_view what)
{
    Step const done = update_and_check(document, set, kept);
    if (done.difference)
        std::cout << "  " << sheet.substr(0, sheet.find('{')) << "after " << what << ": " << *done.difference << "\n";
    CHECK_EQ(done.difference.value_or(""), std::string());
}

// A place read on an element that a run of + or ~ then leaves
// (`p:nth-child(2) + .x`): the element the run ends on turns with that
// place, however far it stands from where a child came or went.
void places_read_before_a_sibling_run()
{
    std::string_view const sheets[] = {
        "p:nth-child(3) + .x { margin-top: 2px }\n",
        "p:first-of-type + .x { margin-top: 2px }\n",
        "p:nth-last-child(4) + .x { margin-top: 2px }\n",
        "p:last-of-type ~ .x { margin-top: 2px }\n",
        "p:nth-child(7) + .x + .y { margin-top: 2px }\n",
        "p:last-of-type + .x ~ .y { margin-top: 2px }\n",
    };
    for (std::string_view const sheet : sheets) {
        Page page = make_page(200);
        dom::Element* list = make(*page.document, "div", "list");
        page.elements.push_back(list);
        auto const add = [&](std::string_view tag, std::string_view classes, dom::Node* before) {
            dom::Element* element = make(*page.document, tag, classes);
            page.elements.push_back(element);
            list->insert_before(*element, before);
            return element;
        };
        for (std::string_view const classes : { "a", "a", "a", "a", "a", "a" })
            add("div", classes, nullptr);
        add("p", "", nullptr);
        add("div", "x", nullptr);
        add("div", "y", nullptr);
        add("div", "x", nullptr);
        add("p", "", nullptr);
        add("div", "x", nullptr);
        add("div", "y", nullptr);
        for (std::string_view const classes : { "a", "a", "a", "a", "a", "a" })
            add("div", classes, nullptr);
        page.body->append_child(*list);
        css::StyleSet set(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
        Kept kept;
        update_and_check(*page.document, set, kept);
        // From the front: out, out, out, out, then back in one by one; a p
        // coming first and going again.
        std::vector<dom::Element*> taken;
        for (int i = 0; i < 4; ++i) {
            auto* const first = static_cast<dom::Element*>(element_child(*list, 0));
            taken.push_back(first);
            first->remove();
            step_matches(*page.document, set, kept, sheet, "a removal at the front");
        }
        for (dom::Element* back : taken) {
            list->insert_before(*back, list->children().front());
            step_matches(*page.document, set, kept, sheet, "an arrival at the front");
        }
        dom::Element* lead = add("p", "", list->children().front());
        step_matches(*page.document, set, kept, sheet, "a p at the front");
        lead->remove();
        step_matches(*page.document, set, kept, sheet, "the p at the front leaving");
        // From the back the same way, and a p coming last.
        taken.clear();
        for (int i = 0; i < 6; ++i) {
            auto* const last = static_cast<dom::Element*>(list->children().back());
            taken.push_back(last);
            last->remove();
            step_matches(*page.document, set, kept, sheet, "a removal at the back");
        }
        for (auto it = taken.rbegin(); it != taken.rend(); ++it) {
            list->append_child(**it);
            step_matches(*page.document, set, kept, sheet, "an arrival at the back");
        }
        dom::Element* tail = add("p", "", nullptr);
        step_matches(*page.document, set, kept, sheet, "a p at the back");
        tail->remove();
        step_matches(*page.document, set, kept, sheet, "the p at the back leaving");
    }
}

// :has() arguments that test a state most elements are in by default
// (:enabled, :optional, :invalid, :read-only, :out-of-range), filed under
// the feature of the state they are the other side of: an element that
// comes or goes in that state turns the anchors above it, and so does a
// control that turns invalid where it was neither valid nor invalid.
void has_reads_states_held_by_default()
{
    struct Case {
        std::string_view sheet;
        std::string_view tag;
        std::vector<std::pair<std::string, std::string>> attributes;
        std::string_view anchor; // the class of the element it goes into
    };
    Case const cases[] = {
        { ".row:has(:enabled) { color: rgb(200, 0, 0) }\n", "button", {}, "row" },
        { ".row:has(:optional) { margin-top: 2px }\n", "input", {}, "row" },
        { ".row:has(:invalid) { padding-left: 3px }\n", "input", { { "required", "" } }, "row" },
        { ".row:has(:out-of-range) { margin-bottom: 1px }\n", "input", { { "type", "number" }, { "min", "5" }, { "value", "1" } }, "row" },
        { ".e:has(:read-only) { margin-bottom: 1px }\n", "span", {}, "e" },
        { ".row:has(> b + :read-only) { margin-bottom: 1px }\n", "span", {}, "row" },
    };
    auto const anchor_in = [](Page& page, std::string_view classes) -> dom::Element* {
        dom::Element* group = group_holding(page, "row");
        if (!group)
            return nullptr;
        for (dom::Node* row : group->children()) {
            if (classes == "row")
                return static_cast<dom::Element*>(row);
            for (dom::Node* child : row->children()) {
                if (child->is_element() && static_cast<dom::Element*>(child)->find_attribute("class")
                    && static_cast<dom::Element*>(child)->find_attribute("class")->value == classes)
                    return static_cast<dom::Element*>(child);
            }
        }
        return nullptr;
    };
    for (Case const& test : cases) {
        auto const make_control = [&](Page& page) {
            dom::Element* control = make(*page.document, test.tag, "");
            for (auto const& [name, value] : test.attributes)
                control->attributes().push_back(dom::Attr { name, value, "", "" });
            page.elements.push_back(control);
            return control;
        };
        {
            Page page = make_page(1000);
            css::StyleSet set(std::vector<css::SheetSource> { { std::string(test.sheet), std::nullopt } });
            Kept kept;
            update_and_check(*page.document, set, kept);
            dom::Element* anchor = anchor_in(page, test.anchor);
            CHECK(anchor != nullptr);
            if (!anchor)
                return;
            dom::Element* control = make_control(page);
            anchor->append_child(*control);
            step_matches(*page.document, set, kept, test.sheet, "an arrival");
            control->remove();
            step_matches(*page.document, set, kept, test.sheet, "a removal");
            // Inside an element that comes and goes with it.
            dom::Element* holder = make(*page.document, "div", "holder");
            page.elements.push_back(holder);
            holder->append_child(*control);
            anchor->append_child(*holder);
            step_matches(*page.document, set, kept, test.sheet, "an arrival inside another");
            holder->remove();
            step_matches(*page.document, set, kept, test.sheet, "a removal inside another");
        }
        // There from the start, and taken out.
        Page page = make_page(1000);
        css::StyleSet set(std::vector<css::SheetSource> { { std::string(test.sheet), std::nullopt } });
        dom::Element* anchor = anchor_in(page, test.anchor);
        CHECK(anchor != nullptr);
        if (!anchor)
            return;
        dom::Element* control = make_control(page);
        anchor->append_child(*control);
        Kept kept;
        update_and_check(*page.document, set, kept);
        control->remove();
        step_matches(*page.document, set, kept, test.sheet, "a removal of one there from the start");
    }
    // A required control that is disabled is neither valid nor invalid;
    // enabled again, it is invalid.
    Page page = make_page(1000);
    std::string_view const sheet = ".row:has(:invalid) { padding-left: 3px }\n";
    css::StyleSet set(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
    dom::Element* row = anchor_in(page, "row");
    CHECK(row != nullptr);
    if (!row)
        return;
    dom::Element* control = make(*page.document, "input", "");
    control->attributes().push_back(dom::Attr { "required", "", "", "" });
    control->attributes().push_back(dom::Attr { "disabled", "", "", "" });
    page.elements.push_back(control);
    row->append_child(*control);
    Kept kept;
    update_and_check(*page.document, set, kept);
    CHECK(kept.styles.at(row).padding_left.value != 3.0f);
    remove_attribute(*control, "disabled");
    step_matches(*page.document, set, kept, sheet, "a control enabled");
    CHECK_EQ(kept.styles.at(row).padding_left.value, 3.0f);
}

// What a :has() argument reads through an argument of its own (`of S`,
// :is(), :not()): a change of it turns the anchors above, like one the
// argument tests itself.
void has_reads_through_arguments()
{
    std::string_view const sheets[] = {
        ".group:has(.leaf:nth-child(2 of .on)) { color: rgb(200, 0, 0) }\n",
        ".group:has(:is(.row > [data-k=\"2\"])) { margin-top: 2px }\n",
        ".group:has(.leaf:not(.off)) { padding-left: 3px }\n",
        ".group:has(:where(.tail:hover)) { margin-bottom: 1px }\n",
    };
    for (std::string_view const sheet : sheets) {
        Page page = make_page(1000);
        css::StyleSet set(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
        Kept kept;
        update_and_check(*page.document, set, kept);
        dom::Element* group = group_holding(page, "row");
        CHECK(group != nullptr);
        if (!group)
            return;
        auto* const row = static_cast<dom::Element*>(element_child(*group, 2));
        auto* const leaf = static_cast<dom::Element*>(element_child(*row, 1));
        toggle_class(*leaf, "on");
        step_matches(*page.document, set, kept, sheet, "a class on");
        set_attribute(*leaf, "data-k", "2");
        step_matches(*page.document, set, kept, sheet, "an attribute set");
        // Every leaf of the group off, then one on again.
        for (dom::Node* each_row : group->children()) {
            for (dom::Node* child : each_row->children()) {
                if (child->is_element() && static_cast<dom::Element*>(child)->find_attribute("class")
                    && static_cast<dom::Element*>(child)->find_attribute("class")->value.starts_with("leaf"))
                    toggle_class(*static_cast<dom::Element*>(child), "off");
            }
        }
        step_matches(*page.document, set, kept, sheet, "every leaf off");
        toggle_class(*leaf, "off");
        step_matches(*page.document, set, kept, sheet, "one leaf back");
        page.document->set_hovered(static_cast<dom::Element*>(row->children().back()));
        step_matches(*page.document, set, kept, sheet, "a hover");
        page.document->set_hovered(nullptr);
        step_matches(*page.document, set, kept, sheet, "the hover gone");
        toggle_class(*leaf, "on");
        step_matches(*page.document, set, kept, sheet, "a class off");
    }
}

// A subject filed under one feature with the rest of its compound kept
// beside it: another rule, in the same sheet or another, that needs no more
// than that feature reaches every element that bears it.
void subjects_filed_twice()
{
    std::string_view const pairs[][2] = {
        { ".on .leaf.pick { color: rgb(200, 0, 0) }\n", ".on .leaf { margin-top: 1px }\n" },
        { ".on .leaf { margin-top: 1px }\n", ".on .leaf.pick { color: rgb(200, 0, 0) }\n" },
        { ".on .leaf.pick { color: rgb(200, 0, 0) }\n", ".on span.leaf { margin-top: 1px }\n" },
        { ".on .leaf[data-k] { color: rgb(200, 0, 0) }\n", ".on .leaf:hover, .on .leaf.x.y { margin-top: 1px }\n.on .leaf:not(.pick) { padding-top: 1px }\n" },
    };
    for (auto const& pair : pairs) {
        Page page = make_page(1000);
        css::StyleSet set(std::vector<css::SheetSource> { { std::string(pair[0]), std::nullopt }, { std::string(pair[1]), std::nullopt } });
        Kept kept;
        update_and_check(*page.document, set, kept);
        dom::Element* group = group_holding(page, "row");
        CHECK(group != nullptr);
        if (!group)
            return;
        auto* const row = static_cast<dom::Element*>(element_child(*group, 0));
        toggle_class(*static_cast<dom::Element*>(element_child(*row, 0)), "pick");
        step_matches(*page.document, set, kept, pair[1], "a pick");
        toggle_class(*group, "on");
        step_matches(*page.document, set, kept, pair[1], "the group on");
        toggle_class(*group, "on");
        step_matches(*page.document, set, kept, pair[1], "the group off");
    }
}

// Compounds of an argument tested above the subject or before an element
// above it: a change of their features reaches the subjects inside and
// after, however deep.
void argument_compounds_reach_far()
{
    std::string_view const sheets[] = {
        ".leaf:is(.row.pick ~ .row *) { margin-top: 1px }\n",
        ".leaf:is(.group.on > .row:first-child *) { margin-top: 1px }\n",
        ".tail:not(:is(.themed, .on) *) { padding-top: 2px }\n",
        ".leaf:where(.row:hover + .row > *) { margin-bottom: 1px }\n",
        ".box:is(.on *) .leaf, .row:is(.pick + *) > .tail { padding-left: 1px }\n",
    };
    for (std::string_view const sheet : sheets) {
        Page page = make_page(1000);
        css::StyleSet set(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
        Kept kept;
        update_and_check(*page.document, set, kept);
        dom::Element* group = group_holding(page, "row");
        CHECK(group != nullptr);
        if (!group)
            return;
        auto* const first_row = static_cast<dom::Element*>(element_child(*group, 0));
        auto* const third_row = static_cast<dom::Element*>(element_child(*group, 2));
        toggle_class(*first_row, "pick");
        step_matches(*page.document, set, kept, sheet, "a pick on the first row");
        toggle_class(*group, "on");
        step_matches(*page.document, set, kept, sheet, "the group on");
        toggle_class(*page.body, "on");
        step_matches(*page.document, set, kept, sheet, "the body on");
        page.document->set_hovered(static_cast<dom::Element*>(element_child(*third_row, 0)));
        step_matches(*page.document, set, kept, sheet, "a hover in a row");
        toggle_class(*first_row, "pick");
        toggle_class(*group, "on");
        step_matches(*page.document, set, kept, sheet, "both off");
        // The hovered leaf moved to another row: the row it left is no
        // longer hovered, and nothing is.
        auto* const leaf = static_cast<dom::Element*>(element_child(*third_row, 0));
        static_cast<dom::Element*>(element_child(*group, 4))->append_child(*leaf);
        step_matches(*page.document, set, kept, sheet, "the hovered leaf moved");
    }
}

// An element marked to be computed whole that is not new (a container
// whose size changed, an element whose custom states changed): what
// changed inside it in the same update still turns the :has() above it.
void kept_subtrees_tell_what_changed_inside()
{
    std::string_view const sheet = ".group:has(.on) { color: rgb(200, 0, 0) }\n"
                                   "body:has(.on) { word-spacing: 3px }\n"
                                   ".leaf { color: inherit }\n";
    Page page = make_page(1000);
    css::StyleSet set(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
    Kept kept;
    update_and_check(*page.document, set, kept);
    dom::Element* group = group_holding(page, "row");
    CHECK(group != nullptr);
    if (!group)
        return;
    auto* const row = static_cast<dom::Element*>(element_child(*group, 1));
    auto* const leaf = static_cast<dom::Element*>(element_child(*row, 0));
    toggle_class(*leaf, "on");
    step_matches(*page.document, set, kept, sheet, "a class on");
    CHECK_EQ(kept.styles.at(group).color.r, 200);
    // The class goes while the row is marked whole.
    toggle_class(*leaf, "on");
    row->mark_style_subtree();
    step_matches(*page.document, set, kept, sheet, "a class off in a row marked whole");
    CHECK(kept.styles.at(group).color.r != 200);
    // A child with the class comes, and goes while the row is marked whole.
    dom::Element* on = make(*page.document, "b", "on");
    page.elements.push_back(on);
    row->append_child(*on);
    step_matches(*page.document, set, kept, sheet, "a child with the class");
    on->remove();
    row->mark_style_subtree();
    step_matches(*page.document, set, kept, sheet, "the child leaving a row marked whole");
    // The anchor itself marked whole: the anchor above it turns.
    toggle_class(*leaf, "on");
    step_matches(*page.document, set, kept, sheet, "the class on again");
    toggle_class(*leaf, "on");
    group->mark_style_subtree();
    step_matches(*page.document, set, kept, sheet, "a class off in a group marked whole");
}

// :has() arguments that read siblings and places inside the anchor
// (`.row:has(> .tail + .e)`), or run on from there (`~ .row .leaf.on`,
// `:nth-child(3) .on`): a child that comes, goes or moves between them
// turns the anchor.
void has_sibling_runs_turn_their_anchors()
{
    std::string_view const sheets[] = {
        ".row:has(> .tail + .e) { margin-top: 2px }\n",
        ".group:has(.row.pick ~ .row .leaf.on) { color: rgb(200, 0, 0) }\n",
        ".group:has(> .row:nth-child(3) .on) { padding-left: 3px }\n",
        ".group:has(> .row:last-child > .tail:first-child) { margin-bottom: 1px }\n",
    };
    for (std::string_view const sheet : sheets) {
        Page page = make_page(1000);
        css::StyleSet set(std::vector<css::SheetSource> { { std::string(sheet), std::nullopt } });
        Kept kept;
        update_and_check(*page.document, set, kept);
        dom::Element* group = group_holding(page, "row");
        CHECK(group != nullptr);
        if (!group)
            return;
        auto* const first_row = static_cast<dom::Element*>(element_child(*group, 0));
        auto* const third_row = static_cast<dom::Element*>(element_child(*group, 2));
        // Between the tail and the empty element of the third row.
        dom::Element* between = make(*page.document, "span", "between");
        page.elements.push_back(between);
        third_row->insert_before(*between, third_row->children().back());
        step_matches(*page.document, set, kept, sheet, "a child between");
        between->remove();
        step_matches(*page.document, set, kept, sheet, "the child between gone");
        toggle_class(*first_row, "pick");
        toggle_class(*static_cast<dom::Element*>(element_child(*third_row, 0)), "on");
        step_matches(*page.document, set, kept, sheet, "a pick and an on");
        // A row out of the front: the third row is second now.
        first_row->remove();
        step_matches(*page.document, set, kept, sheet, "the first row gone");
        group->insert_before(*first_row, group->children().front());
        step_matches(*page.document, set, kept, sheet, "the first row back");
        // A row whose only child is a tail, last.
        dom::Element* last = make(*page.document, "div", "row");
        dom::Element* tail = make(*page.document, "b", "tail");
        page.elements.push_back(last);
        page.elements.push_back(tail);
        last->append_child(*tail);
        group->append_child(*last);
        step_matches(*page.document, set, kept, sheet, "a last row of a tail");
        last->insert_before(*make_text(*page.document, "text"), tail);
        step_matches(*page.document, set, kept, sheet, "text before the tail");
        dom::Element* before_tail = make(*page.document, "i", "");
        page.elements.push_back(before_tail);
        last->insert_before(*before_tail, tail);
        step_matches(*page.document, set, kept, sheet, "an element before the tail");
        group->append_child(*first_row);
        step_matches(*page.document, set, kept, sheet, "the first row moved last");
    }
}

// With no argument, every case. With `<part> <parts>` (part counted from
// 1), the cases that fall to that part: each case stands alone — a page of
// its own, checked whole after every change — and together they take most
// of a minute on one thread, so ctest runs the parts side by side.
int main(int argc, char** argv)
{
    std::size_t part = 0;
    std::size_t parts = 1;
    if (argc == 3) {
        part = static_cast<std::size_t>(std::atoi(argv[1]));
        parts = static_cast<std::size_t>(std::atoi(argv[2]));
        if (part < 1 || part > parts) {
            std::cerr << "usage: " << argv[0] << " [<part> <parts>]\n";
            return 2;
        }
        --part;
    } else if (argc != 1) {
        std::cerr << "usage: " << argv[0] << " [<part> <parts>]\n";
        return 2;
    }
    text::FontManager::instance().set_system_fonts(false);
    std::function<void()> const cases[] = {
        [] {
            bounds();
            nth_of_at_the_root();
            anchor_reaches_its_subjects();
            places_reach_by_feature();
            emptiness_is_the_holders();
            has_sibling_reads_stay_with_the_anchors();
            places_move_from_where_a_child_came();
            argument_features_reach_the_subject();
            has_needs_what_its_argument_reads();
            subjects_need_their_whole_compound();
            held_states_leave_with_the_tree();
            places_read_before_a_sibling_run();
            has_reads_states_held_by_default();
            has_reads_through_arguments();
            subjects_filed_twice();
            argument_compounds_reach_far();
            kept_subtrees_tell_what_changed_inside();
            has_sibling_runs_turn_their_anchors();
            reaches();
            first_letters_handed_down();
            focus_moves_up();
        },
        [] { random_mutations(page_sheet, 0x1234abcdu); },
        [] { random_mutations(argument_sheet, 0x9e3779b9u); },
        [] { random_mutations(has_sheet, 0x51ed27f3u); },
        [] { random_mutations(has_any_anchor_sheet, 0xbb67ae85u); },
        [] { random_mutations(has_sibling_sheet, 0x3c6ef372u); },
        [] { random_mutations(has_every_sibling_sheet, 0x3c6ef372u, 1); },
        [] { random_mutations(state_sheet, 0x2545f491u); },
        [] { random_mutations(places_sheet, 0x243f6a88u); },
        [] { random_mutations(empty_sheet, 0x85a308d3u); },
        [] { random_mutations(empty_above_sheet, 0x13198a2eu); },
        [] { random_mutations(first_letter_sheet, 0x6a09e667u); },
        [] { shadow_trees(0x7f4a7c15u); },
        [] { shadow_trees(0x2c1b3c6du); },
        [] { shadow_trees(0x297a2d39u); },
    };
    std::size_t ran = 0;
    for (std::size_t i = 0; i < std::size(cases); ++i) {
        if (i % parts != part)
            continue;
        cases[i]();
        ++ran;
    }
    // A part with nothing in it is a mistake in how the parts were cut.
    CHECK(ran > 0);
    // SASHFOLD_RESTYLE_SEEDS=n: n more pages of components, each from a
    // seed of its own — the instrument for a path three seeds never take.
    if (char const* const more = std::getenv("SASHFOLD_RESTYLE_SEEDS")) {
        for (int i = 0; i < std::atoi(more); ++i)
            shadow_trees(0x9e3779b97f4a7c15ull * static_cast<std::uint64_t>(i + 1) + 11);
    }
    return test::report("test_incremental_restyle");
}
