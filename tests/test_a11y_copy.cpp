#include "Test.h"

#include "a11y/Copy.h"
#include "a11y/PageSources.h"
#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "layout/Layout.h"

#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// A page's accessibility tree, said to another process and kept there: the
// copy is as the page's own through every change, only what changed is said,
// questions find their way and their answers back, and a page that says what
// is no tree is not believed.

using namespace sashfold;

namespace {

struct Page {
    std::unique_ptr<dom::Document> document;
    css::StyleMap styles;
    layout::LayoutResult layout;
    std::unique_ptr<a11y::StyleMapSource> source;

    explicit Page(std::string_view html)
    {
        document = html::parse_document(html);
        styles = css::resolve_styles(*document);
        layout = layout::layout_document(*document, styles, 800);
        source = std::make_unique<a11y::StyleMapSource>(styles, &layout.root);
    }
    void refresh()
    {
        styles = css::resolve_styles(*document);
        layout = layout::layout_document(*document, styles, 800);
        source->set(styles, &layout.root);
    }
    dom::Element* by_id(std::string_view id) const
    {
        dom::Element* found = nullptr;
        dom::for_each_shadow_including(static_cast<dom::Node&>(*document), [&](dom::Node& node) {
            if (!found && node.is_element()) {
                if (dom::Attr const* attr = static_cast<dom::Element&>(node).find_attribute("id"); attr && attr->value == id)
                    found = &static_cast<dom::Element&>(node);
            }
        });
        return found;
    }
};

// A node's every word.
std::vector<std::uint8_t> words(a11y::NodeData const& node)
{
    a11y::Change one;
    one.nodes.push_back({ node });
    return a11y::encode(one);
}

bool same(a11y::Snapshot const& a, a11y::Snapshot const& b)
{
    if (a.root != b.root || a.nodes.size() != b.nodes.size())
        return false;
    for (auto const& [id, node] : a.nodes) {
        a11y::NodeData const* const other = b.find(id);
        if (!other || words(*node) != words(*other))
            return false;
    }
    return true;
}

a11y::NodeId button_of(a11y::Snapshot const& all)
{
    for (auto const& [id, node] : all.nodes) {
        if (node->role == a11y::Role::Button)
            return id;
    }
    return 0;
}

// Over the line and back, as its bytes.
std::optional<a11y::Change> sent(std::optional<a11y::Change> const& change) { return change ? a11y::decode_change(a11y::encode(*change)) : std::nullopt; }

void the_copy_is_as_the_page_is()
{
    Page page(R"(<!doctype html><title>t</title><h1>Head</h1><p id="p">some <b>bold</b> text</p>
        <table><caption>c</caption><tr><th>a</th><th>b</th></tr><tr><td>1</td><td>2</td></tr></table>
        <ul><li>x<li>y</ul><input id="in" value="v" aria-describedby="p"><input type="range" min="1" max="9" value="3">
        <a href="https://site.test/">there</a><div aria-live="polite" id="live">quiet</div><button id="go">go</button>)");
    a11y::Tree tree(*page.document, page.source.get());
    a11y::Bridge bridge(tree);
    tree.update();
    a11y::Teller teller;
    a11y::Copy copy(0, {}); // (numbered as the page numbers them, to be compared)
    std::optional<a11y::Change> const whole = sent(teller.news(bridge));
    CHECK(whole && whole->nodes.size() > 20 && whole->gone.empty());
    CHECK(whole && copy.take(*whole));
    CHECK(copy.snapshot() && same(*bridge.snapshot(), *copy.snapshot()));
    copy.take_events();
    CHECK(!teller.news(bridge)); // nothing is said twice

    // A word is another: that node and no other, and the event that says so.
    auto& text = static_cast<dom::Text&>(*page.by_id("live")->children().front());
    text.data = "loud";
    text.mark_style_data();
    page.refresh();
    tree.update();
    std::optional<a11y::Change> const word = sent(teller.news(bridge));
    CHECK(word && !word->nodes.empty() && word->nodes.size() < whole->nodes.size() / 2);
    CHECK(word && copy.take(*word));
    CHECK(same(*bridge.snapshot(), *copy.snapshot()));
    bool spoke = false;
    for (a11y::Event const& event : copy.take_events())
        spoke = spoke || (event.type == a11y::Event::Type::Announcement && event.text == "loud");
    CHECK(spoke);

    // And some of it is gone.
    page.by_id("p")->remove();
    page.refresh();
    tree.update();
    std::optional<a11y::Change> const less = sent(teller.news(bridge));
    CHECK(less && !less->gone.empty());
    CHECK(less && copy.take(*less));
    CHECK(same(*bridge.snapshot(), *copy.snapshot()));
}

void questions_are_answered_by_the_page()
{
    struct Sink final : a11y::ActionSink {
        int clicks = 0;
        void click(dom::Element&) override { ++clicks; }
    } sink;
    Page page(R"(<!doctype html><p style="font-weight:700">first line<br>second</p><button id="go">go</button>)");
    a11y::Tree tree(*page.document, page.source.get());
    tree.set_action_sink(&sink);
    a11y::Bridge bridge(tree);
    tree.update();
    a11y::Teller teller;
    std::vector<std::pair<std::uint64_t, a11y::Question>> asked;
    a11y::Copy copy(7, [&](std::uint64_t number, a11y::Question const& question) { asked.emplace_back(number, question); });
    CHECK(copy.take(*sent(teller.news(bridge))));
    a11y::NodeId const button = button_of(*copy.snapshot());
    a11y::NodeId line = 0;
    for (auto const& [id, node] : copy.snapshot()->nodes) {
        CHECK_EQ(id >> a11y::Copy::page_bits, a11y::NodeId { 7 }); // no other page's
        if (node->text == "first line")
            line = id;
    }
    CHECK(button != 0 && line != 0);

    CHECK(copy.ask({ .kind = a11y::Question::Kind::Act, .node = button, .text = "press" }, {}));
    std::optional<a11y::Reply> style;
    std::optional<a11y::Reply> lines;
    CHECK(copy.ask({ .kind = a11y::Question::Kind::Style, .node = line }, [&](a11y::Reply reply) { style = std::move(reply); }));
    a11y::Question where { .kind = a11y::Question::Kind::Lines };
    where.runs.push_back({ line });
    CHECK(copy.ask(where, [&](a11y::Reply reply) { lines = std::move(reply); }));
    CHECK_EQ(asked.size(), std::size_t { 3 });
    for (auto const& [number, question] : asked)
        copy.take_reply(number, a11y::answered(tree, question));
    CHECK_EQ(sink.clicks, 1);
    bool bold = false;
    if (style) {
        for (a11y::Reply::Said const& one : style->style)
            bold = bold || (one.name == "weight" && one.value == "700");
    }
    CHECK(bold);
    CHECK(lines && lines->boxes.size() == 1 && lines->boxes[0].to == 10 && lines->boxes[0].width > 10);
    copy.take_reply(asked.back().first, {}); // twice: nobody waits any more
    // What a page that is gone was asked is let go of.
    auto const waits = std::make_shared<int>(0);
    CHECK(copy.ask({ .kind = a11y::Question::Kind::Style, .node = line }, [waits](a11y::Reply const&) { ++*waits; }));
    CHECK_EQ(waits.use_count(), 2L);
    copy.end();
    CHECK_EQ(waits.use_count(), 1L);
    CHECK(!copy.ask({ .kind = a11y::Question::Kind::Style, .node = line }, {}));
}

a11y::NodeWords node(a11y::NodeId id, a11y::NodeId parent, std::vector<a11y::NodeId> children)
{
    a11y::NodeWords made;
    made.is.id = id;
    made.is.parent = parent;
    made.is.children = std::move(children);
    return made;
}

bool believed(std::vector<a11y::NodeWords> nodes, std::vector<a11y::NodeId> gone = {}, a11y::NodeId root = 1)
{
    a11y::Copy copy(3, {});
    a11y::Change first;
    first.root = 1;
    first.nodes = { node(1, 0, { 2, 3 }), node(2, 1, {}), node(3, 1, {}) };
    CHECK(copy.take(first));
    std::shared_ptr<a11y::Snapshot const> const before = copy.snapshot();
    a11y::Change lie;
    lie.root = root;
    lie.nodes = std::move(nodes);
    lie.gone = std::move(gone);
    bool const taken = copy.take(std::move(lie));
    CHECK(taken || copy.snapshot() == before);
    return taken;
}

void what_is_no_tree_is_not_believed()
{
    CHECK(believed({ node(3, 1, { 4 }), node(4, 3, {}) })); // (the control: one more)
    CHECK(!believed({ node(3, 1, { 4 }) })); // a child that is not there
    CHECK(!believed({ node(4, 3, {}) })); // one that is nobody's
    CHECK(!believed({ node(3, 1, { 2 }) })); // of two parents
    CHECK(!believed({ node(1, 0, { 2, 2, 3 }) })); // twice
    CHECK(!believed({ node(3, 1, { 1 }) })); // the root, below itself
    CHECK(!believed({ node(1, 3, { 2, 3 }), node(3, 1, { 1 }) })); // and in a ring
    CHECK(!believed({ node(4, 5, { 5 }), node(5, 4, { 4 }) })); // a ring beside it
    CHECK(!believed({}, { 1 })); // no root
    CHECK(!believed({}, {}, 9));
    CHECK(!believed({ node(0, 1, {}) }));
    // Another page's node, or one of the browser's own controls.
    a11y::NodeId const other = (a11y::NodeId { 4 } << a11y::Copy::page_bits) | 1;
    CHECK(!believed({ node(3, 1, { other }), node(other, 3, {}) }));
    a11y::NodeWords points = node(3, 1, {});
    points.is.relations.push_back({ a11y::Relation::LabelledBy, { a11y::NodeId { 1 } << 62 } });
    CHECK(!believed({ points }));

    // Text that the system's bus would end the connection for.
    a11y::Copy copy(3, {});
    a11y::Change change;
    change.root = 1;
    change.nodes = { node(1, 0, {}) };
    change.nodes[0].is.name = std::string("a\0b\xFF", 4) + "\xC3\xA9\xED\xA0\x80";
    CHECK(copy.take(change));
    std::string const mark = "\xEF\xBF\xBD";
    CHECK_EQ(copy.snapshot()->find(copy.snapshot()->root)->name, "a" + mark + "b" + mark + "\xC3\xA9" + mark + mark + mark);

    // A place that is nowhere, and bytes that end too soon.
    change.nodes[0].is.bounds = a11y::Rect { std::numeric_limits<float>::quiet_NaN(), 0, 1, 1 };
    CHECK(!a11y::decode_change(a11y::encode(change)));
    change.nodes[0].is.bounds = a11y::Rect { 1, 2, 3, 4 };
    std::vector<std::uint8_t> bytes = a11y::encode(change);
    CHECK(a11y::decode_change(bytes).has_value());
    int read = 0;
    while (!bytes.empty()) {
        bytes.pop_back();
        read += a11y::decode_change(bytes).has_value();
    }
    CHECK_EQ(read, 0);
}

}

int main()
{
    the_copy_is_as_the_page_is();
    questions_are_answered_by_the_page();
    what_is_no_tree_is_not_believed();
    return test::report("test_a11y_copy");
}
